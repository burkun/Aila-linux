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
| `utils/Tokenizer.cpp` | `merges.txt` 按行解析时去掉 CRLF 的 `\r`（POSIX 文本模式不会自动转换，否则所有 BPE 合并规则失效） |
| `utils/SafeTensors.cpp` | 从文件映射向设备拷贝时，把源地址按 4 字节边界拆分（见下） |

## 3.1 两个 Linux 运行时问题

**BPE 合并全部失效。** `tokenizer-compat/merges.txt` 是 CRLF 行尾。Windows CRT 的文本模式会把 `\r\n` 转成 `\n`，POSIX 的 `std::ifstream` 不会，于是每条规则的第二半都带 `\r`，键永远匹配不上，所有文本退化成逐字节 token（`Hello` → 5 个 token，`你好` → 6 个 token）。修复后分词与 Python `tokenizers` 完全一致（`Hello` → `[9419]`，`你好` → `[109266]`）。

**只读文件映射 + 未对齐源指针的 H2D 拷贝。** Level Zero 的 Linux 驱动会把不满足 4 字节对齐的源指针交给一条单独的 “1-way coherent” userptr 路径。对只读的文件映射页，这条路径上的缓存刷新没有生效，拷贝会静默丢掉前 1–3 字节（数据整体错位）。独立 SYCL 实验可以稳定复现：

| 源内存 | 未对齐 | 结果 |
| --- | --- | --- |
| 普通堆（可写） | 任意 | 正确 |
| 文件映射 `PROT_READ` | 对齐 | 正确 |
| 文件映射 `PROT_READ` | 未对齐 | **错位** |
| 同一文件 `PROT_READ\|PROT_WRITE` | 未对齐 | 正确 |

这与 compute-runtime 的修复记录一致：`fix: set misaligned source memory 1-way coherent`（NEO-14443）、`fix: pass ReadOnly flag only for page-misaligned input ptr`、`fix: make misaligned user memory 2-Way coherent`、`fix: l0, tag update on … ext host ptr`（NEO-15663）。

处理方式：张量上传时按 4 字节边界拆分——先把 1–3 字节的头部复制到可写栈缓冲再拷，剩余部分从对齐地址直接拷贝。这样两部分都不再经过那条错误路径，也不需要改动 Aila 原有的运行时环境变量。

修复后 35B 模型的真实模型容差测试（含常规与立即命令列表两种配置）与中文对话均正常。

## 4. 性能对比（A770M 实测）

测试环境：

- Intel Arc **A770M 16 GB**（DG2），最高频率 2,050 MHz，整卡功耗上限 **117 W**
- Intel Core i7-12700H（14C/20T），62 GB RAM
- Ubuntu 24.04，Intel oneAPI 2026.2，Level Zero 1.14.36300

复现命令：

```bash
# 35B：8K 预填充 + 解码
./build-linux-aot/Aila -m ../models/Qwen4-35B-A3B-BNB-NF4 -s 16384 \
    --bench --bench-pp 8192 --bench-tg 64 --bench-iters 3 \
    --bench-warmup 1 --bench-greedy --no-mtp --cpu-threads 8

# 0.6B：2K 预填充 + 256 token 解码
./build-linux-aot/Aila -m ../models/Qwen3-0.6B-BNB-NF4 -s 4096 \
    --bench --bench-pp 2048 --bench-tg 256 --bench-iters 3 \
    --bench-warmup 1 --bench-greedy
```

### Qwen4-35B-A3B（NB4）

| 指标 | JIT | AOT | Windows A770 桌面（README） | AOT / Windows |
| --- | --- | --- | --- | --- |
| 8K 预填充 | 2,160–2,218 tok/s | 2,158 tok/s | 2,503 tok/s | 86% |
| 解码 B1（tg=256） | 54.4 tok/s | 59.2 tok/s | 75.2 tok/s | 79% |
| 解码 B1（tg=64） | 55.9 tok/s | 59.9 tok/s | 75.2 tok/s | 80% |
| MTP 解码 | ~62 tok/s | ~75–83 tok/s | 88.1 tok/s | 85–94% |

MTP 用固定 192 token 输出对比：AOT 下 `--mtp` 3.47 s，`--no-mtp` 4.37 s（同一提示、同一输出长度），约快 26%；按 16.9 ms/token 折算约 83 tok/s。MTP 接受率随内容波动，因此给区间。

压测期间 GPU 平均 1,960 MHz、封装功耗 105 W（接近 117 W 上限），说明处于功耗墙附近。

### Qwen3-0.6B（NB4）

| 指标 | JIT | AOT |
| --- | --- | --- |
| 2K 预填充 | 3,511 tok/s | 3,514 tok/s |
| 解码 | 122.9 tok/s | 122.2 tok/s |

小模型对 AOT 不敏感，已受限于带宽/延迟。

### 结论

- AOT 让 35B 解码提升约 9%，预填充基本不变；0.6B 两种构建持平。
- 与 Windows A770 桌面卡相比，预填充约 86%、解码约 79%、MTP 约 85–94%。
- 剩余差距主要来自硬件形态：A770M 功耗上限 117 W（桌面 A770 225 W）、最高 2,050 MHz、显存带宽略低；35B 的冷专家走 CPU，本机是 12700H 而非 18C Xeon。
- 日常使用建议用 AOT 构建：`tools/server/linux/build.sh --aot`。功耗与温度不同的机器上数字会有波动。

### 主机内存使用（62 GB）

| 配置 | 峰值 RSS | 2K 预填充 | 解码 |
| --- | --- | --- | --- |
| 默认（PLE 文件映射） | 24.0 GB | 1,186 tok/s | 59.7 tok/s |
| `--ple-host-ram` | 45.3 GB | 1,187 tok/s | 59.9 tok/s |

内存分布：

- **约 5.6 GiB**：主机专家 Arena；35B 的 10,240 个专家中，6,538 个常驻显存，3,702 个放主机内存并由 CPU 计算。
- **约 33 GB**：模型分片 `mmap`，落在 page cache（可回收，不计入 RSS）。连续运行时二次加载基本不读盘。
- **可选 11.9 GiB**：`--ple-host-ram` 把 PLE N-gram 表放进匿名内存，并解除 SafeTensors 映射。
- **长上下文**：`AILA_Q4E_KV_STREAM` 在 ≥64K（BF16）或 ≥128K（INT8）时把全量 KV 放到主机内存，配合 `--context 262144 --kv-type auto`。

PLE 放主机内存在本机稳态下没有速度收益（page cache 已经足够热），主要价值是冷启动/慢盘场景避免缺页，以及长上下文的确定性内存占用。短上下文解码受限于 GPU 功耗与显存带宽，增加主机内存不会更快。

磁盘 I/O 实测：模型加载完成后连续跑两次 35B 基准（预填充 + 解码），`/proc/diskstats` 统计到的读写均为 **0 MiB**，推理期间不碰盘。SSD 磨损来自写入，而这里没有写入；`--ple-host-ram` 减少的是冷启动/内存压力时的**读取**（省掉约 11.9 GiB 的重复读盘），不是必需的寿命保护。

### 前缀缓存（cached_tokens）

服务端开启 `--reuse-sessions 1`（默认）后，会保留最多 `--sessions` 个已完成会话，按最长公共前缀复用 KV：

- 新请求的 prompt 完整包含某个已缓存会话的 token 序列时，整段复用，`usage.prompt_tokens_details.cached_tokens` 等于被复用的 token 数；
- 只有部分前缀时，需要命中 prefill checkpoint 才能恢复，否则截断失败，`cached_tokens` 为 0（日志里可见 `lcp>0` 但 `trunc_restored=0`）；
- 视觉请求不复用前缀；
- 该字段现在始终输出，0 表示没有命中。它是服务端会话级 KV 复用，不等同于 OpenAI 的自动哈希前缀缓存。

## 5. 已知限制

- **无 WebUI 移植目标**：Web 资源仍会内嵌进二进制，用 `--no-webui` 关闭路由即可。
- **媒体 worker 不可用**：ASR / 对齐 / TTS / YOLO 的 legacy v1 worker 传输是 Win32 专属，Linux 返回 501。主模型的图像输入已支持（PNG/JPEG 等经 `stb_image` 解码，`/v1/models` 为 `vision:true`）。
- **VRAM 预算查询**：`AILA_Q4E_DXGI_BUDGET` 在 Linux 下退回无效值，Qwen4Exp 的专家缓存按默认上限分配，未按实际可用显存自适应。
- **AOT 默认关闭**：JIT 首次加载会慢一些；需要稳定延迟请用 `--aot` 构建。
- **H2D 对齐拆分只覆盖模型权重加载**：其他从文件映射直接拷贝到设备的代码若遇到未对齐源，需要同样的拆分处理。
- **服务端 `--open`** 通过 `xdg-open` 打开浏览器，没有桌面环境时静默失败。
- 服务端 `ServerV4Tests` 仍依赖 Windows API，Linux 只构建 `AilaServerChatTests` 与 `AilaServerClientTests`。

## 6. 测试

```bash
# 主工程 CPU/ABI 测试
ctest --test-dir build-linux -L 'cpu|abi' --output-on-failure

# 服务端协议与聊天编解码测试
ctest --test-dir build-linux-server --output-on-failure
```

## 7. 安装为开机自启服务（systemd）

当前部署布局（示例路径 `/srv/aila`）：

```
AilaServer / AilaWorker / Aila      # 安装好的二进制
models/Qwen4-35B-A3B-BNB-NF4        # 服务使用的模型
.aila-api-token                     # 鉴权 token（600，方便本地取用）
aila-server.json / aila-server.log  # 服务配置与日志（首次启动生成）
```

- 启动包装脚本：`/usr/local/bin/aila-server`（负责 source oneAPI 环境）
- 鉴权变量：`/etc/aila/aila.env`（`AILA_SERVER_API_KEY`，root:<服务组> 640）
- systemd 单元：`/etc/systemd/system/aila-server.service`

服务参数：`--context 262144 --kv-type auto --mtp=on --no-webui --host 127.0.0.1 --port 8080`。
注意：`--mtp auto` 实际不会开启 worker 的 MTP；需要显式 `--mtp=on`（会预留约 568 MB 显存，专家缓存相应减少）。
262K 自动切到 INT8 KV + 主机流式缓存；默认监听回环地址。

常用操作：

```bash
systemctl status aila-server
sudo systemctl restart aila-server
sudo journalctl -u aila-server -f
```

### Token 鉴权

服务用 Bearer token 鉴权，不需要登录：

```bash
TOKEN=$(cat /srv/aila/.aila-api-token)
curl -H "Authorization: Bearer $TOKEN" http://127.0.0.1:8080/v1/models
curl -H "Authorization: Bearer $TOKEN" -H 'Content-Type: application/json' \
  http://127.0.0.1:8080/v1/chat/completions \
  -d '{"model":"Qwen4-35B-A3B-BNB-NF4","messages":[{"role":"user","content":"你好"}]}'
```

未带 token 返回 `401 invalid_api_key`。

对外暴露时的建议：

1. 不要把 `--host` 改成 `0.0.0.0` 直接暴露明文 HTTP；优先用 Nginx/Caddy 反向代理并加 TLS。
2. 反向代理要转发 `Authorization` 头。
3. 轮换 token：修改 `/etc/aila/aila.env` 后 `systemctl restart aila-server`，同时更新 `.aila-api-token`。
4. 需要限制来源时配合 `--cors-origin` 和防火墙；服务只做 token 鉴权，没有用户体系。
