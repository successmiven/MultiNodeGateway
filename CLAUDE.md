# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## 项目概览

**MultiNodeGateway**：Windows x64 单 EXE 的 OpenAI 兼容 API 多节点中转工具（个人使用，中文界面）。监听 `0.0.0.0:8787`，Bearer Key 鉴权可选；支持 5~10 个上游节点按优先级路由、失败重试→冷却→切换；SSE 真流式透传；SQLite 记录请求/响应全文与 token 统计。对外同时开放三个入口：`/v1/chat/completions`、`/v1/responses`、`/v1/messages`。

`HANDOFF.md` 是权威交接文档，包含完整的历史需求轮次、已修复问题清单和踩坑记录（§5），改动前值得先读。

仓库里还有两个与主程序无关的目录：`DshLauncher/`（独立的单文件 Win32 托盘启动器，用于启动 `dsh web`，自带 build.bat）和 `dsh-toolbox-fix-backup-*` / `dsh-toolbox-upgrade-*`（DeepSeek Harness 的 profile 配置快照，不参与构建）。根目录的 `*.png`、`tetris.html` 是历史遗留产物。

## 构建

技术栈：Qt 5.15.2 + OpenSSL 3.0（均来自 `D:\soft\anaconda3\Library`）+ VS2022 MSVC，CMake VS 生成器。

```powershell
# 构建前必须先停掉运行中的进程
Stop-Process -Name MultiNodeGateway -Force

# 构建（在项目根目录，必须清代理变量，见下方注意事项）
cmd /c 'set no_proxy=&& set http_proxy=&& set https_proxy=&& "E:\soft\Microsoft Visual Studio\2022\Community\Common7\Tools\vsdevcmd.bat" -arch=x64 >nul && cmake --build build --config Release 2>&1'

# 换机器/移动目录后部署 DLL
D:\soft\anaconda3\Library\bin\windeployqt.exe build\Release\MultiNodeGateway.exe
# libssl-3-x64.dll / libcrypto-3-x64.dll 也要放到 exe 旁边（缺失就从 anaconda3\Library\bin 手工拷）
```

构建注意事项（都踩过坑，详见 HANDOFF.md §5）：
- **环境变量里同时存在 `NO_PROXY` 和 `no_proxy` 会让 MSBuild 抛 `MSB6001`**（表现为 CMake 找不到编译器），所以上面命令必须先 `set no_proxy=&& set http_proxy=&& set https_proxy=`。这是 DSH 环境注入的，不是项目问题。
- `build/` 若从别的路径拷来，CMakeCache.txt 里的旧路径会导致构建失败：删掉 `build\CMakeCache.txt` 与 `build\CMakeFiles` 重新 configure。
- **改了头文件里的结构体后若出现莫名的 Qt/堆崩溃（如 `0xc0000005` 崩在 Qt5Core），先干净重建**（删 `build\CMakeFiles`、`build\MultiNodeGateway.dir` 再构建），不要在业务代码里找。
- 程序是 `WIN32` 目标，无 stdout/stderr，调试靠界面或写文件。
- OpenSSL 在 anaconda 树里没有 CMake 配置文件，CMakeLists 用 `find_path`/`find_library` 直接定位，不能用 `find_package(OpenSSL)`。

测试没有统一框架：`tools/` 下是逐个功能的手工验收脚本（python/ps1），见下文。

## 架构

```
src/main.cpp      Qt GUI：MainWindow（节点表+日志表，每秒增量刷新）、NodeDialog（节点编辑+模型探测）、详情对话框（JSON 树视图）
src/db.h/cpp      SQLite 封装（Db 类，内部 mutex + WAL 模式）
src/gateway.h/cpp httplib 服务端：路由/重试/冷却/SSE 流式转发
third_party/      httplib.h（已打本地补丁）、json.hpp（经 src/njson.hpp 别名引入）、sqlite3 amalgamation
resources/        图标：app.ico（rc.exe 编进 EXE）+ app_icon.png（经 icon.qrc/AUTORCC 内嵌给 setWindowIcon）
```

数据文件在 `%APPDATA%\MultiNodeGateway\gateway.db`（WAL 模式）。表：`nodes`、`model_map`、`requests`、`settings`。运行日志在同目录 `gateway.log`（5MB 滚动 4 份，记录启停/请求摘要/流 start-end/异常；程序无控制台且本机 WER 禁用，闪退排查全靠它）。程序有单实例锁（命名互斥量），双开会弹窗退出。

### 核心设计决策（读多个文件才能理解的部分）

- **客户端传的 `model` 用于匹配绑定，未命中时是占位符**：若值与 `model_map.public_name` 相同（或等于某条映射的 `upstream_model`），请求**严格锚定到该映射绑定的节点**——它是唯一候选，即便 priority 更差也优先打它；绑定节点被禁用/不存在直接 503（错误信息说明原因），请求失败只重试该节点、**不会 failover 到其他节点**（避免悄悄换模型），冷却期仍会尝试该节点。未命中任何映射时按优先级路由（含故障转移），实际模型由 `modelForNode()` 决定（优先取该节点自己的绑定，无绑定才透传客户端值）。日志里 `model` 记录客户端原始值，`upstream_model` 记录实际转发值。
- **三套入口共用一个实现**：`handleChat` / `handleResponses` / `handleMessages` 都是薄包装，转调 `handleCompletion(body, res, logicalApi)`。真实上游路径由 `pathForNode(node, logicalApi)` 按节点的 `protocol` 字段（`openai` / `anthropic`）计算。
- **跨协议节点做真实 wire-format 转换**（第十一轮起）：客户端方言与节点协议不一致时（`/v1/messages` ↔ `/v1/chat/completions`），请求和响应都双向转换，流式含完整 SSE 状态机（thinking↔reasoning_content、tool_use↔tool_calls、usage 字段映射、终止事件补齐）。同协议原样透传；`/v1/responses` 始终透传（上游须原生实现 Responses API）。转换判定在 `convDirFor()`，转换器在 `gateway.cpp` 的 `ConvDir` / `StreamConvBase` 一带。
- **`/v1/models` 只列出绑定到启用节点的模型**（禁用节点的映射会被过滤，避免客户端选到不可用模型）。
- **节点协议差异**：`openai` 走 `{base}/chat/completions` 或 `{base}/responses` + `Authorization: Bearer`；`anthropic` 走 `{base}/v1/messages` + `x-api-key` + `anthropic-version: 2023-06-01`，且 `max_tokens` 必填（缺失自动补 4096）。Anthropic 流式以 `message_stop` 结束，没有 `[DONE]`；usage 字段是 `input_tokens`/`output_tokens`。
- **流式转发是"探针 + 真实请求"两段**：探针（`probeOnly=true`）只为确认上游 200，拿到状态码后立刻中断 body（若把 body 读完等于让模型生成两遍，延迟翻倍）。注意探针分支里 `cli.Post()` 会因中断返回错误，不能当连接失败处理，否则节点被误冷却。真实请求通过 httplib 的 chunked content provider 透传；provider **必须 `sink.done()` 后 `return true`**（`return false` 会走 Canceled 分支：客户端收不到结束、日志停在"进行中"）。provider/releaser 在 handler 返回后才执行，状态必须用 `shared_ptr` 按值捕获。
- **provider 里抛异常 = 静默闪退**：chunked provider/releaser 在 httplib 工作线程执行，且位于 `routing()` 的 try/catch **之外**（响应体在 routing 返回后才写）。provider 内部必须自己 try/catch（含 `forwardToNode` 的 `body.dump()`），服务端注册 `set_exception_handler` 兜底。同理 `Gateway::stop()` 必须等在途流结束（`inFlight_` 计数）再销毁 server——否则工作线程里的 provider 还拿着已析构 Gateway 的裸 `this`，堆崩溃且无系统记录。
- **流式日志开始时 INSERT（`finished=0`）、结束时 update**，不能只在 releaser 里写（客户端断开时 releaser 可能不触发）。进行中的流通过 `Gateway::activeStreams()` 暴露内存实时计数器（bytes/textChars），UI 每秒轮询显示。
- **所有上游 HTTP 客户端必须走 `splitUrl()` + `makeClient()`**，不要自己 new `httplib::Client`：前者因为 httplib 的 Client 构造正则不接受带路径的 URL；后者按 scheme 选 `SSLClient`（https 必需，注意 `SSLClient` 继承自 `ClientImpl` 而非 `Client`，返回类型是 `unique_ptr<httplib::ClientImpl>`）。服务端证书校验已关闭（自建端点证书常不受信）。
- **SSE usage 解析必须逐行增量**（维护行缓冲，遇 `\n` 解析）：Responses API 的 `response.completed` 单行可达 40KB+，"保留尾部 N KB 再扫"的滚动窗口会把 JSON 切碎导致 usage 静默丢失。终止事件 `[DONE]` / `message_stop` / `response.completed|incomplete` 都要接受。
- **schema 变更必须同时写进 `Db::migrate()` 的 ALTER TABLE 列表**：`CREATE TABLE IF NOT EXISTS` 不会给已存在的表加列，老库会报 "no such column"。例外：给无主键的旧表加主键列需要整表重建迁移（已有先例见 migrate()）。

### 数据库性能约束（勿破坏）

- `requests` 表**完整保存请求/响应正文**（用户明确要求，平均约 1.4MB/请求），正文列巨大。
- 日志表轮询必须用 `recentLogMeta()`（只查元数据列，正文经覆盖索引 `idx_requests_meta` 读取，不碰表页）；正文只在打开详情时经 `requestById(id)` 按需读取。实测该查询 740ms → 0.26ms。
- **若往 `recentLogMeta()` 的 SELECT 加列，必须同步加进 `idx_requests_meta` 覆盖索引**，否则退回扫正文。
- 不要在热查询里对正文列用 `length()`（SQLite 会读出整个值）。大小用单独存的 `req_len`/`resp_len` INTEGER 列。
- GUI 表格更新是增量式的（内容签名 + 复用 item/cell widget），不要改回每秒全量重建。

### 其他约定

- `third_party/httplib.h` 打过本地补丁：给 `ClientImpl` + `Client` 各加了带 `ContentReceiver` 的 `Post` 重载（流式转发的基础，共 4 处）。**升级 httplib 必须重新打这个补丁**。
- 中文字符串统一用 `\uXXXX` 转义（`QStringLiteral(u8"中文")` 在该 Qt/MSVC 组合下易乱码）。
- 从 DB 读的设置值一律走 `toInt()` 容错，别直接 `std::stoi`。
- `QJsonObject`/`QJsonArray` 的 getter 按值返回，遍历前先绑到具名局部变量（否则是两个临时对象的迭代器，UB）。
- 换图标要同时改两个文件：`resources/app.ico`（EXE/资源管理器图标，走 rc.exe）和 `resources/app_icon.png`（标题栏/任务栏图标，走 qrc 内嵌）。CMake 已开 `CMAKE_AUTORCC` 并定位 anaconda 的 rcc，改 png 后重新构建即生效。
- 发布约定：公开仓库 `github.com/successmiven/MultiNodeGateway`（默认分支 master）。发布 = 把 `build/Release` 的运行时内容收进 `dist/`（exe + 全部 dll + platforms/imageformats/styles/iconengines + vc_redist，不含 CMake 中间产物）→ `Compress-Archive` 成 `MultiNodeGateway-windows-x64.zip`（已 gitignore，只作为 Release 资产）→ `gh release create vX.Y.Z <zip>`。仓库里**不放**构建产物、截图、gateway.db、dsh-toolbox 快照（见 .gitignore）。

## tools/ 验收脚本

不参与构建，可随时删。都是针对真实 `%APPDATA%\MultiNodeGateway\gateway.db` 的验证脚本，**很多会 `DELETE FROM requests` 清日志**，跑之前注意备份。主脚本：

- `verify_all.py <port> <key>`：主验收（模型列表、路由、真流式、token 落库、优先级路由）
- `mock_upstream.py`：自带假上游（:18199，实现两套 API），真上游下线时用它验证 Codex 路径
- `mock_anthropic.py`：假 Anthropic 上游（:18198，/v1/messages 流式+非流式+thinking+tool_use，打印收到的请求体），验证跨协议转换用
- `test_model_routing.py <port>`：模型名匹配回归（alias 严格锚定绑定节点，priority 更差也命中；绑定节点禁用/不可用时 503/5xx 且不漂移；未命中名字按优先级；自起 mock_upstream、经 UIA 点"重新加载"后自动清理）
- 各功能专项：`test_responses_api.py` / `test_anthropic.py` / `test_https_upstream.py` / `test_auth.py` / `test_failover.py` / `test_live_counters.py` 等（用途见 HANDOFF.md §7 的表格）
- `uia_click.ps1` 等 ps1：用 UI Automation 驱动 GUI 点按钮/截图。注意 Qt 控件不是原生 Win32 子窗口，必须走 UIA；右键菜单和双击必须用真实鼠标点击（UIA `InvokePattern` 对 Qt 不可靠）
- `dbcheck.py` / `dbseed.py` / `set_settings.py` / `set_noauth.py` / `fix_settings.py`：直接读写 gateway.db 造测试数据 / 固定端口回 8787

测试上游参考：本地 `http://127.0.0.1:18200/v1` 模型 `qwen3.8-27b`（ninfer，只支持 chat/completions，对 /v1/responses 返回 404；模型加载中会返回 503 `model_loading` 需重试）。排查上游连通性先 `netstat -ano | Select-String ":端口"` 确认在听。