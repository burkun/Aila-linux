# Linux 移植说明

本仓库的原版只支持 Windows。这里记录了在 Linux 上（Intel Arc / DG2，oneAPI 2026.2）移植的范围、改动和用法。

> 适用硬件：已验证 Intel Arc A770M（DG2，16 GB）。其他 Xe-HPG 型号未验证。
> 编译目标默认 JIT（`-DAILA_SYCL_AOT_DG2=OFF`）；需要 AOT 时加 `--aot` 重新构建。

## 1. 构建

依赖：

- Ubuntu 24.04（或相近发行版）
- Intel oneAPI Base Toolkit 2026.2（`/opt/intel/oneapi`）
- Level Zero 运行时与头文件（`libze_loader`、`/usr/include/level_zero`）
- CMake ≥ 3.24、Ninja、Python 3
- 服务端额外依赖：`libjsoncpp-dev`、`libuuid1`/`uuid-dev`、`zlib1g-dev`

服务端固定使用 Trantor 1.5.24 + Drogon 1.9.11（仓库自带 Trantor 补丁）。构建脚本会在首次运行时就地编译这两个依赖到 `build-server-deps/prefix`，不需要 root。

```bash
# 一次构建 CLI + AilaWorker + 服务端（首次会先编译 Drogon/Trantor）
tools/server/linux/build.sh

# 需要 DG2 AOT 设备代码时
tools/server/linux/build.sh --aot
```

产物：

- `build-linux/Aila`：命令行推理
- `build-linux/AilaWorker`：隔离推理 worker（IPC v2）
- `build-linux-server/AilaServer`：OpenAI 兼容 HTTP/SSE 服务（无 WebUI 也可用）

## 2. 启动服务

```bash
# 方式一：脚本（自动 source oneAPI 环境并指定 worker）
tools/server/linux/run-server.sh --model ../models/Qwen3-0.6B-BNB-NF4 --no-webui --port 8080

# 方式二：手动
source /opt/intel/oneapi/setvars.sh
./build-linux-server/AilaServer \
    --worker "$PWD/build-linux/AilaWorker" \
    --model ../models/Qwen3-0.6B-BNB-NF4 \
    --no-webui --port 8080
```

然后按 OpenAI 接口调用：

```bash
curl http://127.0.0.1:8080/v1/chat/completions \
  -H 'Content-Type: application/json' \
  -d '{"model":"qwen3","messages":[{"role":"user","content":"你好"}],"stream":true}'
```

模型需要 Aila 的 BNB NF4 SafeTensors 格式（不是 GGUF）。可用的下载源：

- ModelScope：`Blackwood416/Qwen4-35B-A3B-BNB-NF4`、`Blackwood416/Qwen3.8-Flash-Next-BNB-NF4-v2`
- Hugging Face：`Blackwood416/Qwen3-0.6B-BNB-NF4`、`Blackwood416/Qwen3-4B-BNB-NF4` 等

```bash
modelscope download --model Blackwood416/Qwen4-35B-A3B-BNB-NF4 \
    --local_dir ../models/Qwen4-35B-A3B-BNB-NF4
```

## 3. 移植改动

| 模块 | 改动 |
| --- | --- |
| CMake | Linux 下启用 PIC、全平台查找 TBB、强制包含 POSIX 兼容头；worker/客户端目标加入 Linux 构建 |
| `utils/MemoryMappedFile` | `CreateFileMapping` → `mmap`/`munmap` |
| `memory/LargePages` | `VirtualAlloc` → `mmap(MAP_HUGETLB)`，退回 `MADV_HUGEPAGE` + `mlock` |
| `utils/PosixCompat.hpp` | `_putenv_s`/`_putenv`/`_getpid` → `setenv`/`unsetenv`/`getpid` |
| `ipc/PosixPipe.*` | 基于文件描述符的帧读写（`poll` + `read`/`write`） |
| `runtime/PosixPipeTransport.cpp` | `posix_spawn` 启动 worker，三个管道传帧，`waitpid` 回收 |
| `worker/WorkerMainPosix.cpp` | Linux worker 入口（v1/v2 参数解析、握手身份） |
| `server/SystemTelemetryPosix.cpp` | DXGI/PDH → `/proc` + sysfs（Arc 的 xe 驱动用 `gtidle` 差分估算占用，显存总量取 PCI BAR） |
| `server/MediaWorkerClientPosix.cpp` | 多模态 worker（ASR/TTS/YOLO）在 Linux 上显式返回 501；文本服务不受影响 |
| `server/ServerMainPosix.cpp` | 控制台信号、重启时 `execv` |

## 4. 已知限制

- **无 WebUI 移植目标**：Web 资源仍会内嵌进二进制，用 `--no-webui` 关闭路由即可。
- **多模态不可用**：ASR / 对齐 / TTS / YOLO 的 legacy v1 worker 传输是 Win32 专属，Linux 暂时返回 501。
- **VRAM 预算查询**：`AILA_Q4E_DXGI_BUDGET` 在 Linux 下退回无效值，Qwen4Exp 的专家缓存按默认上限分配，未按实际可用显存自适应。
- **AOT 默认关闭**：JIT 首次加载会慢一些；需要稳定延迟请用 `--aot` 构建。
- 服务端 `ServerV4Tests` 仍依赖 Windows API，Linux 只构建 `AilaServerChatTests` 与 `AilaServerClientTests`。

## 5. 测试

```bash
# 主工程 CPU/ABI 测试
ctest --test-dir build-linux -L 'cpu|abi' --output-on-failure

# 服务端协议与聊天编解码测试
ctest --test-dir build-linux-server --output-on-failure
```
