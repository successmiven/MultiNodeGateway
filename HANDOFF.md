# MultiNodeGateway 交接文档

## 1. 项目概览
Windows x64 单 EXE 的 OpenAI 兼容 API 多节点中转工具（个人使用）。
- 监听 `0.0.0.0:8787`，Bearer Key 鉴权（可留空）
- 客户端：DeepSeek Harness / Codex（标准 OpenAI 协议）
- 支持 5~10 个上游节点（自建、服务器中转、反代均可），按优先级路由
- **请求里的 `model`**：命中 `model_map` 的 `public_name`/`upstream_model` 时严格锚定到该映射绑定的节点（不可用时直接报错、不漂移）；否则是占位符，按优先级路由，实际用哪个模型由本程序按节点决定
- **支持两套 API**：`POST /v1/chat/completions` 和 `POST /v1/responses`（Responses API），两者共用同一套路由/重试/冷却/日志逻辑
- **上游协议可选**：每个节点可标记为 `OpenAI` 或 `Anthropic`（如 `https://api.deepseek.com/anthropic`）。对外同时开放 `/v1/chat/completions`、`/v1/responses`、`/v1/messages` 三个入口
- 失败自动重试 → 冷却 → 切换下一节点；SSE 流式透传；SQLite 日志 + token 统计 + 请求/响应全文
- 数据文件：`%APPDATA%\MultiNodeGateway\gateway.db`（WAL 模式）

**当前状态：已可正常使用。** 原清单 #1~#9 全部处理完毕，端到端验证通过（见 §6）。

## 2. 技术栈与构建环境
| 组件 | 位置/版本 |
|---|---|
| Qt 5.15.2 (MSVC x64) | `D:\soft\anaconda3\Library`（windeployqt 同目录 bin） |
| OpenSSL 3.0.16 | `D:\soft\anaconda3\Library`（`libssl.lib`/`libcrypto.lib` + `include\openssl`）。**必需**，否则无法访问 https 上游 |
| cpp-httplib v0.18.3 | `third_party\httplib.h`（header-only，**已打过本地补丁**，见 §5） |
| nlohmann/json | `third_party\json.hpp`，经 `src\njson.hpp` 别名引入 |
| SQLite amalgamation | `third_party\sqlite3.{c,h}` |
| VS2022 MSVC | 14.39.33519（`E:\soft\...` 与 `D:\soft\...` 都有一份，以 vsdevcmd 找到的为准） |
| CMake 生成器 | VS 17 2022，`build` 目录已按当前路径 `E:\code\codex\多API节点中转` 重新生成 |

构建命令（项目根目录，**用下面这条**）：
```powershell
cmd /c 'set no_proxy=&& set http_proxy=&& set https_proxy=&& "E:\soft\Microsoft Visual Studio\2022\Community\Common7\Tools\vsdevcmd.bat" -arch=x64 >nul && cmake --build build --config Release 2>&1'
```
- 重建前必须先停进程：`Stop-Process -Name MultiNodeGateway -Force`
- 换机器重新部署 DLL：`D:\soft\anaconda3\Library\bin\windeployqt.exe build\Release\MultiNodeGateway.exe`

## 3. 代码结构
```
src/main.cpp      Qt GUI：MainWindow（节点表+日志表）、NodeDialog（含模型探测）
src/db.h/cpp      SQLite 封装（Db 类，内部 mutex + WAL）
src/gateway.h/cpp httplib 服务端 + 路由/重试/冷却/SSE 真实流式转发
third_party/      httplib.h(已打补丁), json.hpp, sqlite3.*
tools/            验证脚本（python/ps1），见 §7
```

### 数据库表
- `nodes(id, name, base_url, api_key, extra_headers, priority, enabled)`
- `model_map(id, public_name UNIQUE, node_id, upstream_model)` — 节点绑定哪个上游模型（客户端传什么 model 都会被忽略，见下）
- `requests(ts, node_id, node_name, model, status, prompt_tokens, completion_tokens, stream, error, upstream_model, req_body, resp_body)`
  - `model` = 客户端传来的原始值（仅记录用）；`upstream_model` = 实际转发用的模型名
  - `req_body` = 完整转发请求体；`resp_body` = 上游返回内容（流式截断到 256KB）
- `settings(k, v)` — 持久化 port / authKey / retriesPerNode / cooldownMs

**schema 变更走 `Db::migrate()`**：`CREATE TABLE IF NOT EXISTS` 不会给已存在的表加列，所以新增列必须同时写进 `migrate()` 的 ALTER TABLE 列表，否则老库会报 "no such column"。

### 路由逻辑（gateway.cpp handleCompletion）
1. **客户端传的 `model`**：命中 `model_map`（`public_name`，或等于某条映射的 `upstream_model`）时**只允许**该映射绑定的节点（即使优先级更差；节点被禁用/不存在直接 503，请求失败只重试该节点、不 failover 到其他节点）；未命中（`gpt-4o`、`claude-3`、空串、随便编）时按优先级路由 + 故障转移。
2. 候选节点按 priority 升序（enabled 且不在冷却期）。
3. 对每个候选节点，用 `modelForNode()` 决定实际模型：优先取 `model_map` 中绑定到该节点的 `upstream_model`；该节点没有绑定时才把客户端的值原样透传。
4. 非流式：每节点最多 `retriesPerNode` 次重试（Sleep i*1s）；4xx(除429) 视为硬失败直接换节点。
5. 流式：**先探针**（NullSink 打一次，确认上游 200）→ 再发真实请求流式透传到客户端。
6. 失败节点冷却：软失败累计到 `retriesPerNode+1` 次才进 `cooldownMs` 冷却；4xx 走短冷却(≤60s)。
7. 每次请求写 requests 日志；流式的 token 用量与响应内容在 `resource_releaser` 里补写。

### 两套 API 的关系
`handleChat` / `handleResponses` / `handleMessages` 都是薄包装，转调 `handleCompletion(body, res, logicalApi)`：
| 客户端路径 | logicalApi | 落到 OpenAI 节点的路径 | 落到 Anthropic 节点的路径 |
|---|---|---|---|
| `POST /v1/chat/completions` | `/chat/completions` | `{base}/chat/completions` | `{base}/v1/messages` |
| `POST /v1/responses` | `/responses` | `{base}/responses` | `{base}/v1/messages` |
| `POST /v1/messages` | `/messages` | `{base}/chat/completions` | `{base}/v1/messages` |

- `forwardToNode()` 收的是 **logicalApi**（逻辑 API 名），真实路径由 `pathForNode(node, logicalApi)` 按节点协议计算。
- **这是路径改写，不是格式转换**：请求体原样转发，响应体原样返回。所以拿 OpenAI 客户端打 Anthropic 节点会收到 Anthropic 格式的响应。
- `stream_options` 只对 OpenAI 的 chat/completions 加（Anthropic 和 Responses 都不认）。
- Anthropic 要求 `max_tokens` 必填，缺失时自动补 4096。
- **`/v1/responses` 是透传，不是协议转换**：上游必须自己实现 Responses API。实测 `:18100` 原生支持（流式事件完整），`:18200`（ninfer）只支持 chat/completions，对 `/v1/responses` 返回 404。
- **上游可用性会变**：调试时先确认端口在听（`netstat -ano | Select-String ":18100"`）。18100 有时是关的，此时所有 `/v1/responses` 都会 502。`tools/mock_upstream.py` 是一个自带的假上游（18199），实现了两套 API 且会发一个 40KB 的 `response.completed` 事件，专门用来在真上游下线时验证 Codex 路径。

## 4. 已修复问题清单（原 #1~#9 → 全部完成）
1. ~~【严重】主窗口"启动服务"按钮没有 connect~~ → 已补 `toggleService()`：点击即 new Gateway → updateSettings → start/stop，状态灯/按钮文案/端口&Key 只读态同步切换。
2. ~~【严重】db.cpp schema 字符串缺引号~~ → 改为 `" error TEXT DEFAULT '');"`，并补 `settings` 表与 `requests(ts)` 索引；`sqlite3_exec` 现在会打印 errmsg，不再静默失败。
3. ~~【中】流式转发是"收完整个 body 再回放"~~ → 改为真正流式：给 httplib 增加了带 `ContentReceiver` 的 `Post` 重载（§5），上游 chunk 到达即写下游。实测 25~49 次分段投递、时间跨度 0.6~1.2s。
4. ~~【中】handleModels 会实时请求每个上游 /models~~ → 现在**只**返回 `model_map.public_name`，不联网、不泄露上游模型名。
5. ~~【低】markFailed 逻辑冗余，首次失败即冷却~~ → 改为"重试预算耗尽才冷却"，硬失败走短冷却。
6. ~~【低】Node.extraHeaders GUI 未提供编辑入口~~ → NodeDialog 新增"额外请求头 (JSON)"输入框。
7. ~~【低】设置不落库~~ → 新增 `settings` 表；端口/Key 改动即存，重启后自动载入。
8. ~~【低】模型下拉不醒目、token 用量未展示~~ → 模型列显示 `可见名 → 上游名`；日志表新增分开的 prompt/completion Tokens 列与"详情"列（错误信息）。
9. ~~【低】src/main.new 残留~~ → 已删除。

### 第二轮需求（用户追加，已完成）
- **model 字段变成纯占位符**：不再用客户端 model 去查 `model_map` 锁节点，改为忽略它；实际模型由 `modelForNode()` 按节点决定。实测 `gpt-4o` / `claude-3` / 空串 / `whatever` 全部正常路由到该节点绑定的 `qwen3.8-27b`。
- **节点列表新增两列**：`本节点 Token (输入/输出)`（来自 `requests` 按 node_id 聚合）和 `最后请求`（`MAX(ts)`，完整到秒）。
- **请求日志详情**：日志表拆成 `客户端模型 / 实际模型 / 节点 / 状态 / Tokens / 详情`；详情列显示 `json · 双击看详情`（或 `stream · …`，失败时显示错误）。**双击任意行**或**单击"详情"列**打开详情对话框，里面分上下两栏显示"转发给上游的请求体"（JSON 美化）和"上游返回内容"，并带复制按钮。请求体按用户要求**完整保存**，不做截断。

### 第四轮需求（用户追加，已完成）
用户报三个现象，根因互不相同：
1. **"流式在结束后才显示在请求日志中，不是实时的"** —— 整条日志原先只在 `resource_releaser` 里写，而 releaser 要等响应彻底结束（或客户端断开）才触发。现在改为**流开始时就 INSERT 一行**（`finished=0`），结束时用 `updateRequest()` 回填 tokens/正文/状态。界面上未完成的流显示黄色"进行中"、详情列显示"接收中…"。副作用：**客户端中途断开也会留下记录**（以前整条请求会凭空消失）。
2. **"接入 DSH 时不停止"** —— `set_chunked_content_provider` 的 provider 必须**返回 true** 并调用 **`sink.done()`** 来收尾。之前为了防重入返回 `false`，httplib 会把它当成 `Error::Canceled`：既不写终止 chunk（客户端永远等不到结束），也**不触发 releaser**（日志永远停在"进行中"）。现在用一个 `st->done` 标志保证只跑一次上游流，之后 `sink.done(); return true;`。
3. **"接入 CODEX 时请求日志不显示 TOKENS，也没算进节点总数"** —— 两个独立 bug 叠加：
   - **usage 解析用了 8KB 滚动窗口**：Responses API 把 usage 放在 `response.completed` 事件里，而该事件携带**整个累积响应对象**（实测单行 40KB）。旧逻辑只留最后 8KB 再从头扫，JSON 被切碎 → `parse` 抛异常 → usage 静默丢失。已改成**逐行增量解析**（维护 `lineBuf`，遇到 `\n` 就解析），并用 `oldparse.cpp` 对照证明：同一个 60KB 事件，旧算法 `0/0`、新算法 `59/1234`。
   - **传输错误会丢掉已解析的 usage**：下游客户端挂断时 httplib 返回 `Connection handling canceled`，原代码直接 `return 0`，把已经解析出来的 token 扔了。现在只要已解析到 usage 就返回 200 保留。

### 第五轮需求（用户追加，已完成）
**接入远程 HTTPS 上游时报 `The plain HTTP request was sent to HTTPS port`。**
根因：`httplib::Client(host, port)` 只会说**明文 HTTP**。`splitUrl()` 明明解析出了 `scheme`，但构造 client 时被丢掉了，于是对 443 端口发了明文请求。
修复：
1. `CMakeLists.txt` 定义 **`CPPHTTPLIB_OPENSSL_SUPPORT`** 并链接 OpenSSL（`D:/soft/anaconda3/Library` 下的 `libssl.lib` / `libcrypto.lib`；该目录树没有 `OpenSSLConfig.cmake`，所以用 `find_path`/`find_library` 直接定位，不能用 `find_package`）。
2. 新增 `makeClient(UrlParts)`：`https` 走 `httplib::SSLClient`，其余走 `ClientImpl`。注意 **`SSLClient` 继承自 `ClientImpl` 而不是 `Client`**，所以返回类型必须是 `std::unique_ptr<httplib::ClientImpl>`。
3. 关闭服务端证书校验（`enable_server_certificate_verification(false)`）：自建/私有端点常有不被信任的证书，开启校验会直接失败。
4. 模型探测（"自动探测模型"）以前也自己 `httplib::Client` 拼一遍，同样报错；已改为复用 `splitUrl()` + `makeClient()`。**以后凡是要发上游请求的地方都必须用这两个函数，不要自己 new client。**
5. 部署时把 `libssl-3-x64.dll` / `libcrypto-3-x64.dll` 放到 exe 旁边（windeployqt 通常会带，缺失就手工从 `anaconda3\Library\bin` 拷）。

实测：`https://maas-api.cn-huabei-1.xf-yun.com/v2`（模型 `spark-x2.5-4b`）非流式与流式都 200，50KB 流正常分段，token 正确落库并计入节点；模型探测列出 6 个模型；另测 `https://api.deepseek.com/v1` 也能连通；本地明文 HTTP 上游无回归。

### 第六轮需求（用户追加，已完成）
**原来只支持 OpenAI 形式的 base_url，现在也支持 Anthropic 形式（如 `https://api.deepseek.com/anthropic`）。**
做法：**节点新增"协议"字段**（`nodes.protocol`，`openai` / `anthropic`），它同时决定两件事：
| 协议 | 上游路径 | 鉴权头 |
|---|---|---|
| `openai` | `{base}/chat/completions` 或 `{base}/responses` | `Authorization: Bearer <key>` |
| `anthropic` | `{base}/v1/messages`（base 里已有 `/vN` 时不再重复加） | `x-api-key: <key>` + `anthropic-version: 2023-06-01` |

- 对外**同时开放三种入口**：`/v1/chat/completions`、`/v1/responses`、`/v1/messages`，共用同一套路由/重试/冷却/日志。客户端说 OpenAI 就发 chat/completions，说 Anthropic 就发 messages，不需要改客户端。
- `handleCompletion(body, res, logicalApi)` 里的第三个参数是**逻辑 API 名**（不是真实路径）；真实路径由 `pathForNode(node, logicalApi)` 按节点协议算出来。这样同一个逻辑 API 落在不同协议的节点上会走不同的上游路径。
- 注意：**协议是"透传"不是"转换"**。OpenAI 客户端打到 Anthropic 节点上会得到 **Anthropic 格式的响应体**（因为只是把请求换路径发过去，没有做双向格式翻译）。日志里能看到 `实际模型` 是 Anthropic 的模型名。
- usage 解析已兼容 Anthropic：其 `usage` 在**顶层**、字段是 `input_tokens`/`output_tokens`；流式分散在 `message_start`（input）和 `message_delta`（output）两个事件里，因此 `readUsage()` 会分别检查顶层、`response` 子对象和 `message` 子对象。
- Anthropic 要求 `max_tokens` 必填，缺失时补 4096。
- 模型探测：Anthropic 没有 `/models`，改为对 `/v1/messages` 发一个 `max_tokens=1` 的探针，返回 200/400 都算连通（400 说明模型名不对但 URL+key 是对的）。
- 界面：节点表新增"协议"列（Anthropic 橙色 / OpenAI 蓝色），节点编辑对话框新增"协议"下拉。

实测 `https://api.deepseek.com/anthropic`：原生 `/v1/messages` 非流式与流式（`message_start`/`content_block_delta`/`message_delta`/`message_stop` 齐全）都 200；OpenAI 入口也能把它当上游用；token 正确落库并计入节点（`input_tokens`→输入、`output_tokens`→输出）。


### 第七轮需求（用户追加，已完成）
用户反馈两点：**① 请求日志要显示到秒；② 转发很慢（本质是网络代理，官方直连很快）。**

**② 是个真 BUG，而且是这轮的主要工作。** 实测数据（deepseek anthropic，同样的 prompt）：

| | 首字节 | 总耗时 | 响应体 |
|---|---|---|---|
| 直连上游 | 0.00s | 2.4s | 22KB |
| 网关（修复前） | **4.7s** | **9~14s** | 100KB |
| 网关（修复后） | **0.13s** | **2.6s** | 24KB |

根因：**流式请求会对上游发起"完整的两次生成"**。原设计为了"首字节前仍可故障转移"，先发一个探针请求确认上游 200，然后再发一次真实请求把内容转发给客户端。问题在于探针是**把整个流式响应完整读完**（等于让模型把整篇答案生成一遍），读完就丢掉——所以每次流式请求都付了双倍的生成时间。
修复：给 `forwardToNode()` 加 `probeOnly` 参数，探针在 `response_handler` 里拿到状态码后**立刻 `return false` 中断 body**，不再等模型生成完。注意两点：
- `return false` 会让 `cli.Post()` 返回错误，所以不能按"连接失败"处理——探针分支要先看 `isOk`（在 response_handler 里单独记下 `status`），再返回 200/非 200。
- 一开始漏了这点，结果探针被判失败 → 节点被冷却 → 后续请求报 `no available nodes`。

**非流式**仍是"收完整包再回给你"（`res.set_content()` 的固有行为）。实测总耗时已经和直连持平（2.2~2.5s vs 2.4~2.7s），因为那 2.4s 是模型生成 400 token 的时间，不是转发开销。非流式的"首字节"看不出差别是因为它本来就没有中间数据。

**①** `fmtTime()` 的格式从 `MM-dd HH:mm` 改成 `MM-dd HH:mm:ss`，时间列加宽到 140px。数据库里 `ts` 本来就是毫秒精度，不用改。

### 第八轮需求（用户追加，已完成）
四项，其中第 2 项踩到一个严重的崩溃问题。

1. **日志时间到秒**：已在第七轮完成（`MM-dd HH:mm:ss`）。
2. **进行中的请求看不到实时数据和 token** —— 已实现。数据库行仍只在流结束时才有 token，所以新增了**内存实时计数器**：
   - `Gateway::StreamState` 里加 `std::atomic<int64_t> bytes / textChars`，在上游 chunk 到达时累加（`bytes` = 原始字节；`textChars` = 从 SSE delta 里解析出的正文字符数，OpenAI/Anthropic/Responses 三种格式都覆盖）。
   - `Gateway::activeStreams()` 暴露 `rowId/nodeId/nodeName/model/bytes/textChars/startedMs`；流的 insert/erase 用 `liveMu_` 保护。
   - UI 每秒刷新一次（`refreshTimer` 1000ms），进行中的行显示黄色"进行中"，Tokens 列显示 `~3501 字 / 6.3s`，详情列显示 `接收中… 84.5K`。
3. **日志右键删除 / 清空**：`logTable` 设 `CustomContextMenu`，菜单为"删除这条记录"（`Db::removeRequest(id)`）和"清空全部日志"（`Db::clearRequests()`，带确认框）。
4. **详情窗口改造**：可自由缩放（`setSizeGripEnabled(true)` + 最小尺寸），底部四个按钮切换四种视图：
   - **请求体 JSON 解析** / **响应体 JSON 解析**：`QTreeWidget` 折叠树（字段/值两列，`expandToDepth(1)`），可逐层展开。
   - **请求体正文** / **响应体正文**：纯文本。流式响应的"正文"会先做 SSE 拆解，只显示客户端实际渲染的文本（即 DSH/Codex 里看到的内容）。
   - 流式响应的"JSON 解析"不再直接解析原始 SSE（那不是一个 JSON 文档），而是把每个 `data:` 事件组装成**JSON 数组**，每个事件可展开。

### 第八轮踩的坑：Qt 崩溃其实是「增量编译没跟上头文件」
现象：长流式请求 + UI 每秒刷新时，进程以 `0xc0000005` 崩在 `Qt5Core_conda.dll` 固定偏移（事件日志可查）。二分定位到"只要 UI 读 `activeStreams()` 的结果就崩，不读就正常"，但代码本身没问题。
根因：`main.cpp` 是用**旧版 `gateway.h`** 编译的，而 `gateway.cpp` 用的是新版——`Gateway::LiveStream` 这个结构体两边布局不一致，`main.cpp` 按错误的大小拷贝返回的 vector，**踩坏堆**，最终在 Qt 的下一次分配处爆出来。
**结论：改动头文件里的结构体后如果出现莫名其妙的 Qt/堆崩溃，先做一次干净重建**（删 `build\CMakeFiles` 与 `build\MultiNodeGateway.dir` 再 configure + build）。别在业务代码里找。

同时修掉一个真实的 UB：`QJsonObject`/`QJsonArray` 的取值函数是**按值返回**的，`for (auto it = doc.object().begin(); it != doc.object().end(); ...)` 会拿着两个不同临时对象的迭代器比较，必须先把 `doc.object()` 绑到具名局部变量再遍历（`makeJsonTree` 里三处已修）。

### 第九轮需求（用户追加，已完成）
**JSON 解析视图看不清，需要美化。** 看截图确认了根因：`QTreeWidget` 开了 `setAlternatingRowColors(true)`，但全局样式表里只写了 `QTableWidget { alternate-background-color: ... }`——`QTreeWidget` 不在选择器内，于是它用的是**调色板默认的浅色交替底色**，而全局 `QWidget { color:#e0e0e0 }` 又把文字设成浅色 → **浅底浅字**，隔行完全看不清。

改动：
1. 给 `QTreeWidget` 单独写样式（深色底 + 深色交替行 + 浅色字 + 选中色 + 表头），不再依赖全局表。
2. **按类型着色**：字段名浅蓝 `#9cdcfe`、字符串橙 `#ce9178`、数字绿 `#b5cea8`、`true/false/null` 蓝 `#569cd6`、`{ n }`/`[ n ]` 容器摘要灰 `#7f848e`。容器值带 tooltip 说明元素个数。
3. **长字符串截断到 240 字**并在 tooltip 里保留全文——否则一整篇作文塞进一个单元格，树完全没法看。
4. 列宽：字段列 280 可拖，值列自动拉伸。
5. **自动展开第一串容器**（最多 3 层）：第一个顶层键常常是 `max_tokens` 这种标量，展开它没意义；现在会往下找到第一个有子节点的项并展开，打开就能看到嵌套内容。
6. **节点数上限 4000**（超出追加一行提示）：长流可能有上千个事件，不限制会卡。
7. 解析失败时不再只显示前 200 字，改为截断显示并保留全文 tooltip。

### 第十轮需求（用户追加，已完成）
**界面卡顿，拖动都卡。** 排查出**两个叠加的性能问题**，都在每秒一次的 `refresh()` 里。

**问题 1：每秒重建整张表（约 1400 个 item）**
原来无条件 `setRowCount()` + 每个单元格 `new QTableWidgetItem`，每个节点行还 `new QCheckBox` 再 `setCellWidget`。日志表 200 行 × 7 列 = 1400 个对象每秒创建并销毁一遍，控件重建又引起整表重新布局 → 拖动持续掉帧。
改法：
- 每个可见行算一个**内容签名**，签名没变就整行跳过。
- 新增 `setCell()`：复用已有 `QTableWidgetItem`，只有 text/颜色/tooltip 真的变了才写。
- **复选框只创建一次**，之后用 `QSignalBlocker` 更新文字/勾选/tooltip（避免误触发 `toggled`）。
- 行数/行标识（`logRowIds_`）变了才 `setRowCount`。
- `fmtTime`/`fmtFullTime` 不再每次构造 `QLocale`（每秒 200+ 次），改用 `QDateTime::toString`。

**问题 2：`length(req_body)` 让每次查询读 2.17GB（真正的大头）**
"详情"列要显示请求体大小，原实现用 `length(COALESCE(req_body,''))`。SQLite 对 TEXT 求 `length()` 必须读出整个值——库里累积了 **2.17GB** 请求体，于是每秒读几百 MB。该查询实测 **740~1136ms**。
改法（两层）：
1. 新增 `req_len`/`resp_len` INTEGER 列，写日志时顺手存，查询不再碰正文。
2. **更关键**：`finished`/`req_len`/`resp_len` 在表结构里排在巨大的 `req_body`/`resp_body` **之后**，SQLite 读它们仍要跨过正文。因此加**覆盖索引** `idx_requests_meta`，把热查询需要的列全放进去，查询只走索引、完全不碰表页。

实测：`logQuery` **740ms → 0.26ms**；`refresh()` 总耗时 **811ms → <2ms**。

验证 UI 线程响应（`SendMessageTimeout(WM_NULL)` 会阻塞到 UI 线程空闲，等价于拖动感受）：
| 场景 | 平均 | 最大 | >50ms 样本 |
|---|---|---|---|
| 空闲 | 0.11 ms | 0.2 ms | 0/60 |
| 流式传输中（372KB） | 0.17 ms | 0.7 ms | 0/60 |

**附带清理**：当时日志只剩 3 行，但库文件 4.8GB（2.4GB 主库 + 2.4GB WAL），585207 页里 585195 页是空闲页。已 `wal_checkpoint(TRUNCATE)` + `VACUUM`，**4.79GB → 45KB**（`integrity_check` 通过，节点/映射/设置都完好）。

### 数据库变更（第十轮）
- `requests` 新增 `req_len` / `resp_len`（INTEGER，写日志时算好），取代热查询里的 `length(body)`。老库启动时只对**最近 2000 行**回填一次（全表扫描多 GB 正文会卡住启动）。
- 新增覆盖索引 `idx_requests_meta(ts DESC, id, node_id, node_name, model, status, prompt_tokens, completion_tokens, stream, error, upstream_model, finished, req_len, resp_len)`。**热查询依赖它**：以后若往 `recentLogMeta()` 的 SELECT 加列，必须同步加进这个索引，否则会退回扫正文（从 0.26ms 变 740ms）。
- 新增 `idx_requests_node(node_id)` 供 `nodeStats()` 的 GROUP BY 使用。

### 第十一轮需求（用户追加，已完成）
用户报两个现象：① **没有启用的节点（的模型）也出现在列表里**；② **Claude Code 接网关代理时收不到回复——界面上日志是 200"正常回复"，客户端却解析不出内容**。

根因（都已实测复现）：
1. `handleModels`（`GET /v1/models`）原来返回**全部** `model_map` 映射，不看节点启用状态。禁用了节点后，它的模型仍出现在客户端（Claude 的模型列表）里；选中后请求会被静默路由到别的启用节点（model 是占位符），或者无可用节点时 503。
2. 跨协议节点原来只做**路径改写**：Claude Code 以 Anthropic 协议打 `/v1/messages`，唯一启用的节点是 OpenAI 协议（workbuddy），网关把请求改写到 `/chat/completions` 转发、把 OpenAI 格式的响应**原样透传**回去。Claude 期望 `message_start/content_block_delta/...` 的 Anthropic SSE，收到 `chat.completion.chunk` 解析不了 → "接不到回复"；而网关侧日志 200、token 齐全，看起来一切正常。

修复（全部在 `gateway.cpp`，无 schema 变更）：
1. **`/v1/models` 只列出绑定到启用节点的模型**（按 `nodes.enabled` 过滤）。
2. **实现 Anthropic ↔ OpenAI 真实 wire-format 转换**（`ConvDir`：客户端方言与节点协议不一致时启用；同协议仍原样透传；`/v1/responses` 保持透传不变）：
   - 请求转换：`system`（含消息里的 system role）→ OpenAI system 消息；Anthropic content blocks（text/image/tool_use/tool_result）↔ OpenAI messages（含 role:tool、tool_calls、image_url data URL）；`tools.input_schema` ↔ `tools[].function.parameters`；`tool_choice` 语义映射（any↔required 等）；Anthropic 特有字段（thinking/metadata/context_management/output_config）丢弃或尽力映射（effort→reasoning_effort 未做，直接丢弃）。探针请求也用转换后的 body，否则严格上游会对异形 body 回 400 导致误 failover。
   - 响应转换（非流式）：OpenAI `chat.completion` ↔ Anthropic `message`；`reasoning_content` ↔ thinking 块；`tool_calls` ↔ tool_use 块（arguments 字符串与 input 对象互转）；`finish_reason` ↔ `stop_reason`；usage 字段名互换（prompt/completion_tokens ↔ input/output_tokens）。
   - 响应转换（流式）：两个 SSE 转换器类（`OpenAISSEToAnthropic` / `AnthropicSSEToOpenAI`，基类 `StreamConvBase` 负责按行拆 `data:`）。OpenAI→Anthropic 维护块状态机：thinking 块先开先关、text 块、tool_use 块（arguments 分片转 `input_json_delta`），结尾补 `message_delta`（stop_reason+usage）+`message_stop`；Anthropic→OpenAI 把事件映射回 chunk（thinking_delta→reasoning_content、text_delta→content、tool_use/input_json_delta→tool_calls 分片），结尾补 finish_reason chunk、usage chunk、`data: [DONE]`。**无论上游多早断掉，finish() 都会补齐终止事件，客户端不会挂死**。上游若无视 stream=true 回了整包 JSON，转换器会把它当单个合成事件转换（兜底）。
   - `forwardToNode` 的 `stream_options.include_usage` 条件扩为 `/chat/completions` **或** `/messages`（openai 节点服务 anthropic 客户端时也要 usage，否则转换出的 message_delta 里 output_tokens 为 0）。
   - 错误响应：客户端走 `/v1/messages` 时按 Anthropic 错误格式返回（`{"type":"error","error":{...}}`，type 按状态码映射）。
   - 日志里流式 `resp_body` 现在记录**转换后**（客户端实际收到的）字节，详情视图直接可见 Claude 看到的内容。
3. 新增测试工具 `tools/mock_anthropic.py`（:18198，实现 Anthropic `/v1/messages` 流式+非流式+thinking+tool_use，并打印收到的请求体），用于验证 O2A 方向。验证时临时插了一个 anthropic 协议节点（priority 调换来回切换路由方向），测完已删除。

验收（全部实测通过）：
- `/v1/models` 只返回启用节点的模型 ✔
- 真实 Claude Code 请求体（库里 60KB、含 context_management/thinking/metadata/output_config/15 个 tools）重放 `/v1/messages` 流式 → 完整合法 Anthropic SSE（thinking 块→text 块→message_delta usage 14726/38→message_stop）✔
- A2O 非流式/流式/工具调用（thinking、text、tool_use 块、input_json_delta 分片、stop_reason=tool_use、usage 落库）✔
- O2A 非流式/流式/工具调用（reasoning_content、tool_calls 分片、finish_reason=tool_calls、usage chunk、[DONE]）✔；mock 收到的请求确认已转成 Anthropic 格式（x-api-key + anthropic-version + system 提取 + tool_result 块）✔
- 同协议透传回归：OpenAI 客户端→OpenAI 节点、Anthropic 客户端→Anthropic 节点均不变 ✔

第十一轮踩的坑（已修，记录防重蹈）：
- **`finish()` 里遍历 `openBlocks_` 时 `closeBlock()` 会 erase 元素**：`for (i=0; i<v.size(); ++i) close(v[i])` 隔着元素删，导致第二个块永远收不到 `content_block_stop`。必须先快照再遍历。
- **Anthropic 真实流里 thinking 块在 text 块开始前就要 `content_block_stop`**：转换器现在开 text 块前先关 thinking 块，事件顺序与原生 API 一致。
- 复现/验证"客户端收不到"这类问题的最快路径：直接从库里捞真实 `req_body` 重放（`SELECT req_body FROM requests WHERE id=...` 写临时文件 + `curl --data-binary @file`），比手造请求体逼真得多。

### 第十二轮需求（用户追加，已完成）：代码审核修复 + 程序图标

对第十一轮后的全部代码做了一次审核，修掉以下问题（都已构建+回归验证）：

1. **`nodes_` 存裸指针 → 改 `shared_ptr<NodeState>`**：GUI 增删/启停节点会 `reloadNodes()` 重建 vector，而在飞的流式 provider 还握着节点引用几分钟，裸指针会悬垂。现在 `cands`/`served`/provider 捕获全是 shared_ptr 拷贝，reload 只释放网关自己的引用。
2. **流式提交时不重置节点故障状态**：探针 200 后直接 `return` 进流式分支，`lastUsedMs`/`consecutiveFails` 只在非流式成功路径重置。现在提交点（探针或 body 成功）统一重置。
3. **`Db::migrate()` 整表重建 SQL 漏了 `req_len`/`resp_len`**：老库（无 `id` 主键）走重建迁移后这两列消失，后续热查询报 no such column。重建语句已补齐列 + `COALESCE` 拷贝 + 重建三个索引。验证：造无主键旧库启动应用，迁移后列/索引/旧数据全在。
4. **转换器缺类型守卫**：跨协议转换里对客户端可控的 JSON 直接 `.get<>()`（delta 为 null、usage 为字符串、image source.data 非字符串等都会抛异常，被外层 catch 吞掉后整条流静默变空）。已补 `is_object`/`is_string`/`is_number_integer` 守卫。
5. **纯 JSON 兜底路径发两个矛盾的 finish chunk**（AnthropicSSEToOpenAI）：兜底合成 chunk 时带一次 finish_reason，`finish()` 结尾又发一次。改为兜底只记录 `finishReason_`，终止 chunk 统一发一次。
6. **`synthesizeChunk` 不给 tool_calls 补 `index`**：非流式 message.tool_calls 条目通常没有 index，handleEvent 的 `value("index", 0)` 会把多个工具调用全塌缩进同一个块。已按位置补 index。
7. **流式转换器丢掉"上游无视 stream=true 返回纯 JSON"的情况**：行解析器只认 `data:` 行，纯 JSON 体（尤其带换行的美化 JSON）会被整段吞掉，客户端只收到终止事件。`StreamConvBase` 新增 `rawBuf_`（仅在没见过任何 SSE 事件时累计原始字节，上限 16MB），两个 `finish()` 的兜底改从 rawBuf_ 解析整体。

图标：`resources/app.ico`（rc.exe 编进 EXE，资源管理器/任务栏）+ `resources/app_icon.png`（经 `icon.qrc` + AUTORCC 内嵌，`QApplication::setWindowIcon` 用于标题栏）。图案是"中心枢纽 + 5 个彩色节点"，对应多节点中转的语义。CMake 已开 `CMAKE_AUTORCC` 并定位 anaconda 的 rcc。

### 第十四轮需求（用户反馈，已完成）：莫名其妙的闪退 —— 加日志 + 修崩溃窗口

用户反馈程序"莫名其妙闪退"。排查结论与修复：

**排查过程**（本机 WER 被禁用 → 无事件、无 dump，只能间接取证）：
- `gateway.db` 的 requests 表有两段长时间空洞（14:40→16:10、16:10→16:42），每段开头都卡着一条 `finished=0` 的流式请求——进程死在流中间。其中 16:10 是测试脚本杀的旧进程；16:42 那次是用户手动重启。
- 库里全部请求/响应正文 UTF-8 校验通过（排除 dump 抛异常的主路径）；当时进程仅 ~60-85MB（排除内存）；事件日志无崩溃记录。
- 代码审查锁定了能解释闪退的三个真实缺陷（都只在流式路径上触发，与日志空洞形态吻合）：
  1. **服务重启/停止时的悬垂 `this`**：流式 chunked provider 在 httplib 工作线程里跑，`stop()` 里 `server_.reset()` 会销毁线程池并 join 工作线程，但工作线程当时正在执行的 provider 捕获的是裸 `this`（还要读 `cfgMu_`/`db_`）。`stop()` 不等待在途流结束 → 析构与 provider 并发 → 堆崩溃。点"停止服务"再马上"启动服务"（或关窗口瞬间有流在跑）就中招。
  2. **provider 里无保护的异常出口**：`handleCompletion` 的流式分支里 `forwardToNode`（含 `body.dump()`）在 provider lambda 内被调用，位于 httplib `routing()` 的 try/catch **之外**（响应体是在 routing 返回后才写的）。任何异常（如 nlohmann dump 对畸形输入抛 316）都会逃出工作线程 → `std::terminate` 静默退出。
  3. **双实例同抢一个端口**：实测两个进程可以同时 LISTENING 18201（httplib 的 SO_EXCLUSIVEADDRUSE 在 Windows 上不阻止这种场景），再叠加共享同一个 WAL 库，状态混乱且难排查。

**修复**：
- **文件日志**（新增，回答"闪退有日志吗"——之前没有，现在有了）：`%APPDATA%\MultiNodeGateway\gateway.log`，5MB 滚动保留 4 份。记录启动横幅（版本/pid）、服务启停、节点重载、每个请求一行摘要（模型/节点/token/大小/错误）、流的 start/end、handler 异常全文。`LogFile`/`glog()` 在 gateway.cpp 实现，main.cpp 里 `glogInit(DbDir())`。以后再闪退直接看这个文件最后几行。
- **`Gateway::stop()` 等待在途流**：新增 `inFlight_` 计数（provider 建立时 +1、releaser 里 -1），stop 时最多等 5 秒让流自然结束，超过才带警告销毁。配合 main.cpp 改为**复用同一个 Gateway 实例还是新建**保持不变（stop 等待已覆盖崩溃窗口）。
- **provider 全程 try/catch**：流式 provider 里 `forwardToNode`/`finish()` 都包了 catch 并写日志；`forwardToNode` 内 `body.dump()` 也单独 catch（返回 502 而不是崩）。
- **httplib `set_exception_handler`**：routing() 内抛出的异常记录到日志并回 500，不再静默。
- **单实例锁**：`CreateMutexA("Local\\MultiNodeGatewaySingleInstance")`，第二个实例弹提示框退出（实测生效）。
- **StreamState 加 mutex**：`done` 标志改为锁内判断；`st->resp` 的读写分别在 provider（持锁全程）和 releaser（取 body 时持锁）保护，消除并发读写 std::string 的理论竞态。

**验证**：用真实 1.4MB Claude Code 请求（库里存的 row 2970）重放流式+非流式均 200；连跑 3 轮"流进行中点停止→立即启动"压力测试进程存活；`test_model_routing.py` 全过；`verify_all.py` 仅两个旧断言失败（期望的映射节点被禁用，属测试数据问题非回归）；跨协议 anthropic mock 路径正常。

### 第十三轮需求（用户反馈，已完成）：按模型名匹配绑定的节点

用户现象：启用了多个节点，按模型名（`model_map` 里的客户端可见名）请求时，仍走优先级最靠前的节点，而不是该模型绑定的节点（日志：`model=qwen4-2080Ti` 却被发到 `workbuddy` 并换成 `deepseek-v4.1-flash`）。

根因：第二轮把 `model` 定为纯占位符后，`handleCompletion` 只按 priority 排节点，`modelForNode()` 又只看"当前节点自己的绑定"（节点没绑定就透传客户端值），客户端传来的模型名从未用来选节点。于是 `qwen4-2080Ti → 节点 118` 的绑定只在 118 恰好被选中（优先级相同、并发排序）时才生效。

修复（`src/gateway.cpp` `handleCompletion`，无 schema 变更）：
1. 请求开始读 `model_map`，若 `requestedModel` 等于某个 `public_name`（或某个 `upstream_model`），记下 `wantNodeId`/`wantUpstream`。
2. 候选节点排序后（priority 升序，同 priority 按 id 稳定排序），把绑定节点用 `std::stable_partition` 提到候选列表最前面 → alias 请求优先打绑定节点，**即使它的 priority 更差**。**（后续修正：见下）**

**后续修正（用户补充要求：命中绑定的模型即使绑定节点不可用也不能漂移到其他节点）**：
用户发现绑定节点（2080Ti）被禁用后，`qwen4-2080Ti` 的请求全部漂移到了 workbuddy（被换成了 `deepseek-v4.1-flash`），这等于悄悄换了个模型。改为**严格锚定**：
- `wantNodeId > 0` 时，候选列表**只有**这个绑定节点：绑定节点被禁用 / 不存在 → 直接返回 503 并在错误信息里说明是哪个绑定节点不可用（`model 'X' is bound to node 'Y', which is disabled` / `... no longer exists`），不尝试其他节点；绑定节点请求失败（连不上 / 4xx / 5xx）→ 只对该节点按 `retriesPerNode` 重试，重试完仍失败就直接返回错误（502 或上游状态码），不 failover 到其他节点。
- 绑定节点在冷却期时**仍然尝试**它（锚定后没有别的可回退对象，冷却时拒绝反而更糟；成功即恢复正常）。
- 未命中任何绑定的 model 名（占位符）保持原样：按 priority 路由 + 故障转移 + 冷却。
- 错误响应格式按入口方言：`/v1/messages` 返回 Anthropic `{"type":"error",...}`，其余返回 OpenAI `{"error":...}`；日志照常写入（node 为空、status 503/502、error 带原因）。
3. `modelForNode(node)` 对绑定节点返回该 alias 的 `upstream_model`；其他节点仍取自己的绑定，无绑定才透传客户端值。未命中任何映射的 model 值（占位符/乱填）保持原行为：按 priority 路由。
4. 该逻辑对 `/v1/chat/completions`、`/v1/messages`、`/v1/responses` 三个入口一致（共用 `handleCompletion`），跨协议转换路径同样生效。

验收（`tools/test_model_routing.py 18201` ALL PASS，含 4 组）：
1. 绑定到 priority=999 节点的 alias 请求落到该节点且 `upstream_model` 为该 alias 的绑定值，即使 workbuddy 优先级更高。
2. 未知名字仍走 priority 最高节点（workbuddy）。
3. 绑定节点被禁用 → 503，错误信息说明绑定节点禁用，其他节点没有收到请求、没有 200。
4. 绑定节点指向死端口 → 5xx，其他节点没有收到请求、没有 200。
- 自起 `mock_upstream.py`、通过 UIA 点"重新加载"加载临时节点、结束后自动清理。手测 `qwen4-2080Ti`（绑定节点 2080Ti 已禁用）/chat/completions 流式与非流式、/v1/messages 均 503 且不漂移；`workbuddy` 与未知名字仍 200。

脚踩坑：UIA `InvokePattern.Invoke()` 对 Qt 按钮是**异步**的——返回时槽函数未必已在 GUI 线程执行。自动化脚本点"重新加载"后必须轮询 `/v1/models`（或 sleep）确认节点已加载再发请求；另外测试断言不要取全局最新日志行（本机可能有其他客户端同时请求网关），要按请求 id 区间 + model 过滤。

注意对既有文档的修正：HANDOFF §1/§3 和 CLAUDE.md 中"model 是纯占位符、不参与选路"的说法改为"模型名命中 `model_map` 时用于选节点，未命中时按优先级"。

### 数据库变更（第八轮）
- 新增 `recentLogMeta()`：只查元数据（不含 `req_body`/`resp_body`，用 `length()` 返回大小）。**日志表必须用这个**——之前每秒把 200 行的完整正文（每行最多 256KB）拉进 Qt 字符串，一秒几十 MB 的分配量，是崩溃的直接触发条件。正文改用 `requestById(id)` 在打开详情时按需读取。
- 新增 `removeRequest(id)` / `clearRequests()`。

### 数据库变更（第六轮）
`nodes` 表新增 `protocol TEXT DEFAULT 'openai'`（走 `Db::migrate()` 的 ALTER TABLE，老库自动补列，已有节点默认 openai）。

### 数据库变更（第四轮）
`requests` 表新增：
- `finished INTEGER DEFAULT 1` —— 0 表示流仍在进行
- **`id INTEGER PRIMARY KEY AUTOINCREMENT`** —— 原先没有主键，无法原地更新行。SQLite 不能 ADD 主键列，所以 `Db::migrate()` 会在检测到缺 `id` 时**重建整张表**并迁移旧数据（`requests_new` → `DROP` → `RENAME`）。`logRequest()` 现在返回行 id。

### 第三轮需求（用户追加，已完成）
- **支持 Responses API**：客户端（Codex 等）会请求 `http://127.0.0.1:8787/v1/responses`，之前网关没有这个路由、且上游也没有该接口，报 `404 Not Found`。现在新增 `POST /v1/responses`，与 chat/completions 共用同一套 路由/重试/冷却/日志 逻辑（`handleCompletion(..., "/responses")`），流式与非流式都支持。
- 同时把 `forwardToNode()` 里的上游路径参数化（原来写死 `/chat/completions`），`handleChat`/`handleResponses` 只是传入不同路径。
- token 统计兼容 Responses 的 `input_tokens`/`output_tokens` 字段名与 `response.completed` 嵌套结构，所以两套 API 在界面上看到的是同一组 token 列。

### 附带修掉的隐藏 bug（原清单未列出，但会导致功能不可用）
- **`httplib::Client` 不接受带路径的 URL**：`Client("http://h:1/v1")` 的构造正则用 `regex_match` 锚定，匹配失败后会把整串当主机名，导致所有转发报 `Could not establish connection`。已加 `splitUrl()` 拆 host/port/basePath，转发路径 = `basePath + "/chat/completions"`。
- **非流式成功时没有把上游 body 挂到 `res`**：`forwardToNode(..., nullptr, ...)` 把 body 丢掉了，客户端收到 `Content-Length: 0`。现在用内存 DataSink 收集后 `res.set_content(okBody)`。
- **流式内容提供者/释放器按引用捕获局部变量 → 进程崩溃**：`res.set_chunked_content_provider` 的 provider 与 releaser 在 `handleChat` 返回后才执行，`&req / &log / &sp / &sc` 全是悬垂引用，实测进程直接挂掉（`%LOCALAPPDATA%\CrashDumps` 可见 dump）。现全部改为 `shared_ptr` 按值捕获。
- **`db.cpp: upsertNode(const Node&)` 里给 `n.id` 赋值**：常量对象无法修改（C3490）。之前因为 schema 建表失败一直没编译到；改为 `Node&`。
- **鉴权 Key 存不进去**：`QLineEdit::editingFinished` 在构造期就会触发 `saveSettings()`，把空值写回 DB 覆盖已存的 Key。加了 `settingsLoaded_` 闸门。
- **`std::stoi` 解析设置值可能抛异常**（DB 里是脏数据时直接崩）：加 `toInt()` 容错。
- **`NowMs()` 用的是 `GetTickCount64()`，那是系统开机时长不是墙钟时间**：所有 `ts` 都是"开机毫秒数"，日志时间显示成 1970-01-01，新加的"最后请求"列把这个老问题暴露了出来。已改为 `GetSystemTimeAsFileTime` 换算成 Unix 毫秒。**注意**：改动前写入的历史行时间戳仍然无意义，必要时清表。

## 5. 踩坑记录（勿重蹈）
- **SQLite 里 `length(text_col)` 会把整个值读出来**。如果这张表存了大量正文（本项目 `requests.req_body` 曾累积 2.17GB），一个每秒执行、看似"只取元数据"的查询就会变成读几百 MB/次。要显示大小就把长度单独存成整数列。
- **列在表里的物理顺序会影响查询成本**：SQLite 读一行的后段列时，要跨过它前面的变长列（正文）。所以 `finished`/`req_len`/`resp_len` 虽然"不是正文"，但排在正文后面照样要遍历正文。解法是把热查询做成**覆盖索引**，让它完全不碰表页。
- **Qt 表格不要每秒全量重建**：`setRowCount` + 每格 `new QTableWidgetItem` + 每行 `new QCheckBox`+`setCellWidget`，在 1400 格规模下会让拖动明显掉帧。正确做法是按内容签名做增量更新，并复用 item 和 cell widget。
- **测 UI 卡顿用 `SendMessageTimeout(hwnd, WM_NULL, ...)`**：它会一直阻塞到 UI 线程处理该消息，直接反映"用户拖动时能不能及时响应"，比看 CPU 占用靠谱。
- **`DELETE` 不会缩小 SQLite 文件**，空间进 freelist 复用；要真正回收得 `VACUUM`，WAL 则要先 `wal_checkpoint(TRUNCATE)`。判断是否值得 VACUUM：`PRAGMA page_count` 对比 `PRAGMA freelist_count`。
- **`tools/` 里的验证脚本会 `DELETE FROM requests`**（否则断言不准），它们操作的是**真实** `%APPDATA%\MultiNodeGateway\gateway.db`。跑之前要意识到这会清掉日志；重要数据请先备份。
- httplib::Client 不接受完整 URL，必须拆成 host/port + basePath 前缀
- **httplib::Client 只说明文 HTTP**：对 https 端口用它就会得到 `The plain HTTP request was sent to HTTPS port`。必须按 scheme 选 `SSLClient`，并编译时定义 `CPPHTTPLIB_OPENSSL_SUPPORT`。`SSLClient` 的基类是 `ClientImpl`（不是 `Client`）。
- **anaconda 的 OpenSSL 没有 CMake 配置文件**，`find_package(OpenSSL)` 会失败；要用 `find_path`/`find_library` 指到 `D:/soft/anaconda3/Library/{include,lib}`。
- **Anthropic 协议要点**：路径 `/v1/messages`；鉴权 `x-api-key` + 必填的 `anthropic-version: 2023-06-01`；`max_tokens` 必填；`usage` 在**响应顶层**且字段是 `input_tokens`/`output_tokens`。流式事件为 `message_start`（含 input_tokens）→ `content_block_delta` → `message_delta`（含 output_tokens）→ `message_stop`，**没有 `[DONE]`**。没有 `/models` 接口。
- **探针请求千万别把 body 读完**：流式转发前的"探针"只为拿状态码，如果在 `response_handler` 里 `return false` 中断 body，还要注意 `cli.Post()` 会因此返回错误——不能当成连接失败，否则节点会被误判故障并冷却。正确做法是在 `response_handler` 里另存 `status`，探针分支据此返回。
- **写自动化断言时别把终态写死成 `[DONE]`**：Anthropic 上游以 `message_stop` 结束。`test_stream_terminates.py` 已改成两者都接受。
- **改了头文件里的结构体后出现莫名 Qt/堆崩溃 → 先干净重建**（删 `build\CMakeFiles`、`build\MultiNodeGateway.dir`）。增量编译如果没跟上头文件，两边结构体布局不一致，会以"崩在 Qt 分配里"的形式暴露，很能浪费时间。
- **流式 provider 在 httplib 工作线程里跑，且位于 `routing()` 的 try/catch 之外**：响应体是 routing 返回后才写的，provider/releaser 里抛的任何异常都会逃出线程 → `std::terminate` 静默退出。provider 内部必须自己 try/catch，服务端还要注册 `set_exception_handler` 兜底 routing 内的异常。
- **服务 stop/restart 时不能直接销毁 server**：在途流的 provider 捕获着 Gateway 的裸 `this`，`server_.reset()` 销毁线程池时 provider 可能还在跑 → 堆崩溃。stop() 必须等在途流结束（见 `inFlight_` 计数）。另外本机 WER 被禁用，这类崩溃**不留任何系统记录**，只能靠自己的文件日志（`gateway.log`）定位。
- **两个 MultiNodeGateway 实例可以同时绑定同一端口**（实测双 LISTENING 18201），叠加共享 WAL 库后状态混乱；已用命名互斥量做单实例锁。
- **Qt 菜单项的 UIA `InvokePattern` 不可信**：它会直接触发 action，但 `QMenu::exec()` 不会返回该 action，于是 `if (chosen == del)` 分支不执行。验证右键菜单必须用真实鼠标左键点击菜单项位置。
- **`QJsonObject`/`QJsonArray` 的 getter 是按值返回**：不要在 `for` 里连续调用 `doc.object()`，会拿到两个不同临时对象的迭代器（UB）。
- **全局样式表要覆盖到每种控件**：`QTableWidget { alternate-background-color }` 不会作用于 `QTreeWidget`/`QListView`。给树/列表开交替行颜色时，要么把该控件也写进样式表，要么会得到"浅底 + 浅字"的不可读效果（深色主题下尤其明显）。
- **`QTreeWidgetItem` 在大数据量下要设上限**：长流式响应可能有上千个事件，每个事件几十个字段，不设上限会构建出几万个 item 并卡住界面。
- **【构建】环境里同时存在 `NO_PROXY` 和 `no_proxy` 会让 MSBuild 的 CL 任务抛 `MSB6001 System.ArgumentException: 已添加项。关键字: NO_PROXY`，表现为 CMake 找不到编译器。** 构建前必须先 `set no_proxy=&& set http_proxy=&& set https_proxy=`（见 §2 命令）。这是 DSH 环境注入的大小写重复变量，不是项目问题。
- **【构建】`build/` 是从别的路径拷来的**：CMakeCache.txt 里的旧路径会让 `cmake --build` 直接失败。换目录后要删掉 `build\CMakeCache.txt` 与 `build\CMakeFiles` 重新 configure。
- `build/CMakeLists.txt` 用 `add_executable(... WIN32)`，程序无 stdout/stderr；调试靠写文件或看界面。
- **httplib v0.18.3 的 `Post` 没有带 `ContentReceiver` 的重载**（只有 `Get` 有）。本项目在 `third_party/httplib.h` 里加了两个重载（`ClientImpl` + `Client` 各一份声明与实现，共 4 处），实现为构造 `Request` 后 `send_()`。升级 httplib 时**必须重新打这个补丁**。
- `response_handler` 在响应头解析完、body 到达**之前**触发（httplib.h 约 L7993 vs L8000），是"先看 status 再决定 body 怎么处理"的正确钩子。
- `set_chunked_content_provider` 的 provider **必须返回 true 直到流结束**，返回 false 会立刻收尾；且 provider 跑在 `handleChat` 返回之后，任何按引用捕获的局部变量都是悬垂的。
- **Qt 控件不是原生 Win32 子窗口**，`EnumChildWindows` 什么都找不到；自动化必须走 UI Automation。且 Qt 的表格在 UIA 里是 `ControlType.Table`（不是 `DataGrid`），单元格支持 `InvokePattern`；但**两次连续 `Invoke()` 不会合并成双击**，要触发 `cellDoubleClicked` 只能用真实鼠标。详情对话框是**子窗口**，在 `RootElement` 的 Children 里找不到，要在主窗口的 Descendants 里搜。
- **多显示器 + 最大化窗口下 UIA 返回的 BoundingRectangle 可能是旧布局坐标**；点击前先 `ShowWindow(hwnd, 3)` + `SetForegroundWindow`，必要时重新获取窗口元素。
- `QTableWidget` 的 `cellClicked` 里的 `currentColumn()` 在信号发出时可能还没更新到被点的列，判断点击列要用信号回调传入的 `col` 参数。
- **UIA 的 `InvokePattern` 对 Qt 表格单元格不能可靠触发 `cellDoubleClicked`**（两次快速 `Invoke()` 会当成两次单击）。要验证双击行为只能用真实鼠标（`SetCursorPos` + `mouse_event` 两次），并且要先 `ShowWindow(hwnd,3)` + `SetForegroundWindow` 保证窗口在前台。
- **模态对话框会阻塞主线程**：详情对话框开着的时候点"启动服务"不会有任何效果（界面卡在 `exec()`）。写自动化脚本时务必先关掉遗留的模态窗口，否则后续所有操作都会"莫名失败"。
- **端口设置会持久化，容易和上游撞车**：`settings.port` 存的是上次退出前的值。如果把它改成 18200（上游的端口）再启动，网关会占住上游端口。调试前先用 `tools/fix_settings.py` 把端口固定回 8787。
- **upstream 的 Responses 支持情况**：`:18100` 原生支持 `/v1/responses`；`:18200`（ninfer）只支持 `/v1/chat/completions`，对 `/v1/responses` 返回 404。切节点时注意这个差异。
- **qwen 的推理模型在小 `max_output_tokens` 下只会输出 reasoning**：`max_output_tokens=24` 时全程只有 `response.reasoning_text.delta`，不会有 `response.output_text.delta`，终止事件是 `response.incomplete` 而不是 `response.completed`。写断言时两者都要接受，别误判成 bug。
- **`set_chunked_content_provider` 的结束方式是 `sink.done()` + `return true`**，不要用 `return false`。httplib 的 `write_content_chunked` 循环是 `while (data_available && ...)`，`data_available` 由 `sink.write()` 是否有数据驱动；`return false` 会走 `Error::Canceled` 分支，**既不写终止 chunk 也不调用 resource_releaser**。表现就是：客户端一直挂着不结束 + 日志停在"进行中"。
- **流式的日志要在开始时写、结束时更新**，不能只在 releaser 里写：releaser 在客户端断开时可能不触发，整条请求会凭空消失。
- **SSE 的 usage 不要用"保留尾部 N KB 再扫"的写法**：Responses API 的 `response.completed` 单行可达 40KB+，滚动窗口会把 JSON 切碎导致 usage 静默丢失。必须逐行增量解析。
- `QStringLiteral(u8"中文")` 在该 Qt/MSVC 组合下容易变乱码，项目统一用 `\uXXXX` 转义。
- 设置项从 DB 读出来一律走 `toInt()`，别直接 `std::stoi`。
- C 盘空间紧张，一切安装放 E/D 盘（现有工具已齐备，无需新装）。
- 测试上游：`http://127.0.0.1:18200/v1`，模型 `qwen3.8-27b`（进程名 `ninfer-kvmem-server`，模型加载中会返回 `model_loading` 503，需稍等重试）。

## 6. 验收流程（已全部实测通过）
自动化脚本在 `tools/`，全部跑通：

```powershell
# 1. 无鉴权模式
& 'D:\soft\anaconda3\python.exe' tools\set_noauth.py
Start-Process build\Release\MultiNodeGateway.exe
.\tools\uia_click.ps1 -ButtonText '启动服务'      # 驱动 GUI 点按钮
& 'D:\soft\anaconda3\python.exe' tools\verify_all.py 8787 ''

# 2. 有鉴权模式
& 'D:\soft\anaconda3\python.exe' tools\set_settings.py   # port=9911 key=testkey123
& 'D:\soft\anaconda3\python.exe' tools\test_auth.py 9911
```
`verify_all.py` 覆盖：模型列表只暴露映射名、非流式路由、流式分段投递（判定"真流式"）、token 落库、未知模型按优先级路由。
`test_model_agnostic.py` 覆盖第二轮需求：8 种任意 model 值（含空串/怪字符）都必须 200，且日志里 `model` 与 `upstream_model` 分别记录正确、请求体非空。
`test_responses_api.py` 覆盖第三轮需求：`/v1/responses` 非流式返回合法的 Responses 结构、流式事件齐全（`response.created` / `response.output_text.delta` / 终止事件）、两种模式 token 与请求/响应体都落库。
`test_live_logging.py` / `test_stream_terminates.py` / `test_abort_logging.py` / `test_codex_path.py` 覆盖第四轮需求：流式进行中即可见、能正常结束、中途断开也留痕、大 usage 事件不丢 token。
`test_https_upstream.py` / `test_http_regression.py` / `test_probe_https.ps1` 覆盖第五轮需求：https 上游可用、明文 HTTP 无回归、TLS 模型探测可用。
`test_anthropic.py` 覆盖第六轮需求：Anthropic 节点可作上游、`/v1/messages` 入口可用、两种入口都能路由到它、token 正确归集。
`test_live_counters.py` 覆盖第八轮需求：长流式请求期间日志行可见且持续增长、结束后回填 tokens。
`test_context_menu2.ps1` / `test_clear_logs.ps1` 覆盖右键删除与清空（注意：Qt 菜单项的 UIA `InvokePattern` 不会让 `QMenu::exec()` 返回该 action，**必须用真实鼠标左键点击**才算数）。
`capture_dialog.ps1` 覆盖详情窗口截图；`seed_fmt_rows.py` 用大 token 值验证 K/M 显示。

手工验收（对应原流程）：
1. 添加节点（URL 填 `http://127.0.0.1:18200/v1`）→ 点"自动探测模型" → 选中 `qwen3.8-27b` → 填"客户端可见名" → 保存 ✔
2. 点"启动服务" → 状态灯变绿、显示 `运行中 http://127.0.0.1:8787/v1` ✔
3. `GET /v1/models` 只返回映射名 ✔
4. `POST /v1/chat/completions` 验证路由、日志与 token 落库 ✔
5. 再加一个指向死端口的节点并把 priority 设为更小 → 请求仍成功（故障转移），且第二次请求延迟下降（死节点已冷却）✔
6. 用任意 model（如 `gpt-4o`）发请求 → 仍走该节点绑定的模型；节点表 "本节点 Token" 与 "最后请求" 更新 ✔
7. 双击日志行 → 弹出详情，能看到完整请求体与上游响应 ✔
8. `POST /v1/responses`（非流式与流式）→ 都返回合法 Responses 结构/事件，并各自落库 ✔
9. 发起一个长流式请求 → **流还在进行时**日志已出现该行（状态"进行中"、详情"接收中…"）；结束后自动回填 tokens 与正文 ✔
10. 长流式请求中途强行断开 → 日志里仍留有该行（不会凭空消失）✔
11. 添加一个 `https://` 上游节点 → "自动探测模型"能列出模型；保存后请求正常转发，**不再出现 `The plain HTTP request was sent to HTTPS port`** ✔
12. 添加一个 Anthropic 节点（协议选 Anthropic，URL 填 `https://api.deepseek.com/anthropic`）→ `POST /v1/messages` 返回 Anthropic 结构；用 `/v1/chat/completions` 打同一个模型也能通；流式事件齐全；token 计入节点 ✔

## 7. tools/ 目录说明
验证/调试脚本，不参与构建，可随时删：
| 文件 | 用途 |
|---|---|
| `verify_all.py` | 主验收脚本（5 组断言） |
| `test_responses_api.py` | Responses API 验收（非流式/流式事件/token 落库） |
| `test_live_logging.py` | 验证流式请求在**进行中**就出现在日志里，结束后回填 tokens |
| `test_stream_terminates.py` | 验证流会正常结束（收到 [DONE]、只有一行日志、不重入） |
| `test_abort_logging.py` | 验证客户端中途断开也会留下日志行 |
| `test_codex_path.py` | Codex 路径：40KB `response.completed` 的 usage 必须落库并计入节点总数 |
| `test_anthropic.py` | Anthropic 协议节点：/v1/messages 透传、OpenAI 入口适配、流式事件、token 落库 |
| `test_live_counters.py` | 长流期间进行中状态与进度（含节点聚合） |
| `seed_fmt_rows.py` | 插入大 token 行，验证 K/M 格式化 |
| `test_context_menu2.ps1` | 右键删除日志行（真实鼠标点击） |
| `test_clear_logs.ps1` | 右键清空全部日志（含确认框） |
| `capture_dialog.ps1` | 打开详情窗口并截图 |
| `bench_stream.py` | 流式延迟对比（直连 vs 网关），用于验证转发效率 |
| `bench_latency.py` | 非流式延迟对比 |
| `add_anthropic_node.py` | 注册/启停 Anthropic 节点（enable/disable） |
| `test_https_upstream.py` | HTTPS 上游验证（非流式/流式/token 落库） |
| `test_http_regression.py` | 明文 HTTP 上游无回归 + 第二个 HTTPS 主机可连通 |
| `test_probe_https.ps1` | 驱动"自动探测模型"按钮验证 TLS 探测 |
| `add_remote_node.py` | 注册远程 HTTPS 节点 |
| `mock_upstream.py` | 自带假上游（:18199），实现两套 API，用于真上游下线时验证 |
| `mock_anthropic.py` | 假 Anthropic 上游（:18198），实现 /v1/messages 流式+非流式+thinking+tool_use，打印收到的请求体，用于验证协议转换 |
| `usagetest.cpp` | SSE usage 解析的单元测试（含 >8KB 事件、跨 chunk 断行） |
| `test_model_agnostic.py` | 验证 model 字段是占位符 + 双模型名落库 |
| `test_stream_logging.py` | 验证流式响应内容/用量落库与节点聚合 |
| `test_auth.py` | Bearer 鉴权 401/200 校验 |
| `test_failover.py` / `test_cooldown.py` | 故障转移与冷却 |
| `verify_stream_timing.py` | 证明流式是真分段而非缓冲回放 |
| `test_migration.py` | 造一个旧 schema 的库，验证 `Db::migrate()` 补列不丢数据 |
| `set_node_url.py` / `fix_settings.py` / `add_mock_node.py` | 切换节点 URL / 端口固定回 8787 / 挂上假上游节点 |
| `uia_click.ps1` / `test_addnode_full.ps1` | 用 UI Automation 驱动 GUI（Qt 控件不是原生子窗口，必须走 UIA） |
| `capture_dialog.ps1` | 打开请求详情对话框并截图（真实鼠标双击，最可靠） |
| `hold_stream2.py` | 起一个长流并在流进行中截图界面 |
| `screenshot.ps1` | PrintWindow 截窗口图 |
| `dbcheck.py` / `dbseed.py` / `set_settings.py` / `set_noauth.py` / `cleanup.py` | 直接读写 gateway.db 造/查测试数据 |

## 8. 后续可做（非阻塞）
- **日志体积增长很快**：请求体是**完整保存**的（用户明确要求，便于看详情），实测平均约 **1.4MB/请求**（客户端每次带完整上下文）。`pruneLogs` 只按天数清理（默认 30 天），没有体积上限。按当前用法，30 天可能到几十 GB。若要控制，可加"只保留最近 N 条正文"或"按体积裁剪"，但这会牺牲详情可查性，需要用户确认后再做。
- **`requests` 表把正文和热列混在一起**是上面性能坑的根源。彻底的做法是把正文拆到独立表（`request_bodies(request_id, req_body, resp_body)`），`requests` 只留小字段；这样热查询天然便宜，也不必依赖覆盖索引。迁移要搬 2GB+ 数据，属于一次性大改。
- **`/v1/responses` 目前是透传**：如果以后要接只实现 chat/completions 的上游（比如 `:18200` 的 ninfer），需要在网关里做 Responses ↔ Chat Completions 的双向协议转换（含 SSE 事件名映射）。
- **流式仍会对上游发两次请求**（探针 + 真实），换来的是"首字节前仍可故障转移"。若更在意上游开销，可改为"首个 chunk 到达后再提交响应头"的单次方案。
- **`finished=0` 的行在进程崩溃后会残留**：启动时可以把超过一定时长的未完成行标记为失败（目前靠人工判断）。`pruneLogs` 只按天数清理。

- 请求体/响应体**完整入库**（用户明确要求），长对话或带图请求会让 `requests` 表快速变大；可以加一个"只保留最近 N 条正文"的清理策略。
- 界面上还没做：节点状态列的冷却倒计时（`Gateway::nodeStatus()` 已返回，仅用作 tooltip）、`modelStats()` 的用量统计面板。

