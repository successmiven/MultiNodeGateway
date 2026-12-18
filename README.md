# MultiNodeGateway — 多 API 节点中转网关

Windows x64 单 EXE 的 OpenAI 兼容 API 多节点中转工具（中文界面，个人维护）。在本地起一个监听端口，把请求按优先级转发给多个上游节点，失败自动重试、冷却、切换；支持真流式（SSE）透传与跨协议实时转换；SQLite 记录每次请求的全文与 token 统计，带图形界面查看。

## 功能

- **三个入口共用一套路由逻辑**：`/v1/chat/completions`、`/v1/responses`、`/v1/messages`。`model` 命中 `model_map` 的客户端可见名（或某条映射的上游模型名）时，请求**只走该映射绑定的节点**——即使其优先级更差，也不会在节点禁用/失败时漂移到其他节点（直接报错，避免悄悄换模型）；未命中时按优先级路由（含故障转移），实际上游模型由节点的绑定决定。
- **多节点优先级路由**：5~10 个上游节点按优先级排序，同节点失败重试若干次后进入冷却，自动切换下一个节点；冷却倒计时在界面上可见。
- **真流式透传**：SSE 逐块转发，首字节前仍可故障转移（探针确认上游 200 后才提交响应）。进行中的流在界面上实时显示字节数/已生成字符数。
- **跨协议实时转换**：客户端方言与节点协议不一致时（`/v1/messages` ↔ `/v1/chat/completions`），请求与响应双向转换，流式含完整 SSE 状态机（thinking↔reasoning_content、tool_use↔tool_calls、usage 映射、终止事件补齐）。同协议原样透传；`/v1/responses` 始终透传（上游须原生实现）。
- **节点协议**：`openai`（`{base}/chat/completions`，Bearer 鉴权）与 `anthropic`（`{base}/v1/messages`，x-api-key，自动补 `max_tokens`）。支持明文与 HTTPS 上游。
- **可选 Bearer Key 鉴权**，密钥存库。
- **图形界面**：节点表（增删改、启停、优先级、状态）、请求日志表（增量刷新、详情 JSON 树视图）、实时流计数器、模型探测。
- **日志入库**：SQLite（WAL 模式），完整保存请求/响应正文与 token 统计，按天清理。日志轮询走覆盖索引，只读元数据不碰正文，大库也不卡。

## 下载与运行

Release 页面下载 `MultiNodeGateway-windows-x64.zip`，解压后双击 `MultiNodeGateway.exe` 即可（运行时 DLL 已一并打包，无需安装 Qt/VC 运行库之外的依赖；若系统缺 VC++ 运行库，压缩包内附 `vc_redist.x64.exe`）。

默认监听 `0.0.0.0:8787`，界面里可改端口和鉴权 Key。数据库在 `%APPDATA%\MultiNodeGateway\gateway.db`。

客户端示例（OpenAI SDK 指向网关即可）：

```python
from openai import OpenAI
client = OpenAI(base_url="http://127.0.0.1:8787/v1", api_key="sk-any-placeholder")
resp = client.chat.completions.create(model="any-placeholder", messages=[{"role": "user", "content": "你好"}])
```

## 构建（开发用）

技术栈：Qt 5.15.2 + OpenSSL 3.0 + VS2022 MSVC（CMake VS 生成器）。本仓库的 Qt/OpenSSL 路径写在 `CMakeLists.txt` 里（`QT_ROOT` / `OPENSSL_ROOT`，默认指向 anaconda 安装树），换机器时改这两个变量。

```powershell
# 构建前停掉运行中的进程
Stop-Process -Name MultiNodeGateway -Force

# 构建（注意清代理环境变量，否则 MSBuild 会抛 MSB6001）
cmd /c "set no_proxy=&& set http_proxy=&& set https_proxy=&& ^
  ""E:\soft\Microsoft Visual Studio\2022\Community\Common7\Tools\vsdevcmd.bat"" -arch=x64 >nul && ^
  cmake --build build --config Release"

# 换机器/移动目录后部署运行时 DLL 到 exe 旁边
D:\soft\anaconda3\Library\bin\windeployqt.exe build\Release\MultiNodeGateway.exe
# libssl-3-x64.dll / libcrypto-3-x64.dll 缺失时从 anaconda3\Library\bin 手工拷
```

发布包打包方式见下文「发布」。

## 项目结构

```
src/main.cpp      Qt GUI（节点表 + 日志表 + 详情对话框）
src/db.h/cpp      SQLite 封装（含 schema 迁移）
src/gateway.h/cpp httplib 服务端：路由 / 重试 / 冷却 / SSE 转发 / 协议转换
third_party/      httplib.h（打过本地补丁，见下）、json.hpp、sqlite3 amalgamation
resources/        程序图标（app.ico 编进 EXE，app_icon.png 内嵌给标题栏）
tools/            手工验收脚本（python/ps1），不参与构建，可随时删
HANDOFF.md        权威交接文档：历史需求轮次、已修问题、踩坑记录
CLAUDE.md         AI 协作指南（构建坑、架构决策、性能约束）
```

## 验收脚本

`tools/` 下是针对真实数据库的手工验收脚本（很多会清日志，跑前备份）。主脚本 `verify_all.py <port> <key>`；自带两个假上游 `mock_upstream.py`（:18199，两套 API）与 `mock_anthropic.py`（:18198，Anthropic 协议），真上游下线时用来验证全部路径。完整清单见 `HANDOFF.md` §7。

## 发布（maintainer）

```powershell
# 1. 构建（见上），windeployqt 部署 DLL 后，把 build/Release 内容收进 dist：
#    保留 MultiNodeGateway.exe、全部 *.dll、platforms/ imageformats/ styles/ iconengines/、
#    translations/（可选）、vc_redist.x64.exe（可选）；删除 *.dir 等 CMake 中间产物。
# 2. 压缩：
Compress-Archive -Path build\Release\* -DestinationPath MultiNodeGateway-windows-x64.zip
# 3. 发 Release：
gh release create v1.0.0 MultiNodeGateway-windows-x64.zip --title "..." --notes "..."
```

## 注意事项

- `third_party/httplib.h` 打过本地补丁（给 `ClientImpl`/`Client` 各加了带 `ContentReceiver` 的 `Post` 重载，流式转发的基础）。**升级 httplib 必须重新打补丁**，共 4 处。
- 服务端 TLS 证书校验已关闭（自建端点证书常不受信）。
- 中文字符串统一用 `\uXXXX` 转义（该 Qt/MSVC 组合下直接写中文易乱码）。