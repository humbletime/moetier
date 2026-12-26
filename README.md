# Moetier — MoE Tier Engine

面向超大 MoE（如 125B 总参 / 8B 激活）本地推理的**零回退、纯正向**加速层。
不改模型格式、不改推理引擎二进制、不降精度、不缩上下文。

## 组件

1. `libmoetier.so`（src/moetier.c）：LD_PRELOAD 用户态 I/O 层
   - 钩 open/openat/pread64/read，按 inode 识别模型文件；
   - 4MiB 块读穿缓存 + 命中锁内拷贝；miss 零延迟透传引擎原生 O_DIRECT 读并免费回填；
   - 启动期单趟页缓存保温线程（帮首条长提示 prefill）；工作集 > 4× 缓存自动纯透传；
   - 实测：同偏移随机 64KiB 读 冷 0.04 GiB/s → 热 26.9 GiB/s。
2. 分层配方（recipes）：kv fp16、--spec 16、--prefill 65536、--mtp-window 8192、
   --suffix-draft 4、resident 56G、ssd_gib 90、--vram-reserve-mib 384、pool-workers 20。
3. bench/round2.sh：重启→测 decode/prefill 的对照脚本。

## 实测（单卡 RTX 5060 Ti 16G + DDR5 96G，Qwen3.8-Flash-Next 132G 包）

| 配置 | decode tok/s | prefill tok/s |
|---|---|---|
| 基線 int8 KV（PCIe4.0x4 卡） | 45-47 | 567 |
| + kv fp16 全显存 | 45.4 | 648 |
| 同配置换到 PCIe5.0x8 卡0（机器自身条件，非引擎功劳） | 57.7 | 1850 |
| + resident 56G / pool-workers 20 | 57.4-58.4 | 1850 |

引擎自身增量（tier_accel ON/OFF 同配置同卡 A/B）：decode +3%（56.5→58.4），
prefill 持平；早前 PCIe4.0x4 配置下保温线程带来 prefill +75%（323→567）。

## 已知边界（诚实）
- 只对读模型文件走 libc pread/read 的引擎生效；纯 io_uring/mmap 只吃页缓存保温。
- Linux/glibc；每架构重编（单 .c）。
- 单卡 decode 的硬瓶颈是 basalt CPU 专家池（AVX-2，GPU 仅 4% 利用率）；
  GPU 替 CPU 算专家 / AVX2 repack 内核（如 PrismML llama.cpp PR#233）属于引擎内核级
  工作，是下一步方向，不在本仓库当前范围内。

## 构建
```bash
make            # 产出 libmoetier.so
LD_PRELOAD=$PWD/libmoetier.so MOETIER_CACHE_GIB=12 <engine-cmd>
```
MIT License.
