# 鸿蒙 PC 形态：Apple Silicon Metal (Venus) 加速与原生 macOS 客户端指南

本文档汇总了在本分支中为 **HarmonyOS 7 (`7.0.0.107`) PC 形态** 新增的图形加速、原生窗口客户端、零 root NAT 网络及辅助工具实现，涵盖架构总览、模块清单、关键修复、构建使用方式与当前已知问题。

> **免责声明**：本仓库不包含任何华为专有固件、镜像或闭源二进制（如 `donor/*.img`、`initramfs.cpio.gz`、`libvirglrenderer.1.dylib`、客体 `libvulkan_virtio.so`）。所有受版权保护或大体积构建产物均通过 `.gitignore` 排除。

---

## 1. 架构总览

```text
┌─────────────────────────────────────────────────────────────┐
│               HarmonyOS 7 PC Guest (QEMU arm64_virt)        │
│                                                             │
│  ArkUI / SceneBoard / ArkWeb (Browser)                      │
│          │                                                  │
│          ▼                                                  │
│  vulkan.hvgr_v210.so (native/vulkan/vulkan_swiftshader_ohos)│
│   ├─ OHOS NativeBuffer / external memory 桥接               │
│   ├─ per-inode 非 dedicated VkDeviceMemory 复用池           │
│   ├─ PRESENT_SRC_KHR → GENERAL 布局改写                      │
│   └─ SwiftShader 自动回退                                    │
│          │                                                  │
│          ▼                                                  │
│  Mesa libvulkan_virtio.so (Venus guest)                     │
│          │ virtio-gpu (Venus)     │ virtio-serial    │ eth0 │
└──────────┼────────────────────────┼──────────────────┼──────┘
           ▼                        ▼                  ▼
┌─────────────────────┐  ┌──────────────────┐  ┌────────────────┐
│ Host QEMU +         │  │ hmos-input-agent │  │ hmos-slirp-net │
│ virglrenderer 1.3.0 │  │ hmos-clip        │  │ (libslirp)     │
│ (Venus / KosmicKrisp│  │ (agent.sock)     │  │ 10.0.2.0/24    │
│  → Apple Metal GPU) │  └────────┬─────────┘  │ 5555→guest:5555│
└──────────┬──────────┘           │            └────────────────┘
           │ fb.shm (seqlock)     │ 1:1 指针 / 键盘 / 剪贴板
           ▼                      ▼
┌─────────────────────────────────────────────────────────────┐
│          HarmonyDesktop.app (Swift + AppKit + Metal)        │
│  ShmDisplayClient (零拷贝) + MetalDisplayView (双缓冲异步)  │
│  AgentClient (光标同步/拖拽/触控板曲线) + RFBClient (回退)  │
└─────────────────────────────────────────────────────────────┘
```

---

## 2. 新增与修改模块清单

| 路径 | 职责 |
| --- | --- |
| `native/vulkan/vulkan_swiftshader_ohos.cpp` | PC 形态 Vulkan ICD 包装层（编译产出 `vulkan.hvgr_v210.so`）：桥接 OHOS 外部内存至 Mesa Venus（失败时自动回退 SwiftShader）、禁用 ASTC、实现显存复用池与布局改写 |
| `native/macos/HarmonyDesktop/` | 原生 macOS 客户端 `HarmonyDesktop.app`（Swift + AppKit + Metal）：`ShmDisplayClient.swift`、`MetalDisplayView.swift`、`AgentClient.swift`、`RFBClient.swift`、`AppDelegate.swift`、`main.swift` |
| `native/macos/hmos_slirp_net.c` | 零 root 宿主 NAT 网络与 `hdc` 端口转发守护进程（基于 Homebrew `libslirp`，编译产出 `bin/hmos-slirp-net`） |
| `native/guest/hmos_input_agent.c` | 客体输入代理：通过 `virtio-serial` 接收 1:1 绝对指针、滚轮、拖拽、光标形状同步；内嵌 `SimulateInputEvent` 拦截消除权限弹窗 |
| `native/guest/hmos_clip.c` | 客体双向 UTF-8 剪贴板代理 |
| `native/guest/drm_venus_probe.c` / `vk_venus_probe.c` / `vk_venus_render_test.c` | 客体 DRM/Venus 诊断探针与最小渲染测试程序 |
| `native/egl/egl_shim.c` | EGL 兼容垫片（`libEGL_impl.so`），修复早期 GPU 进程初始化崩溃 |
| `pc-initrd/` | 自研 PC initramfs 文本脚本备份（`init`、`pc-prep.sh`、`qemu_pc.para`、`pc-init/qemu_pc_skip.cfg`、`pc-init/hmos_input_agent.cfg`，不含任何二进制或厂商文件） |
| `scripts/run-hmos7.sh` | 扩展支持 `HMOS7_GPU=venus`、`hmos-slirp-net`、独立 `iothread`，默认 `5120 MB / 4 vCPU / 4G BAR / 1408×880` |
| `scripts/build-pc-tools.sh` | 一键编译客体辅助工具、`HarmonyDesktop.app` 与 `hmos-slirp-net` |
| `scripts/launch-pc-desktop.sh` | 启动防休眠（`caffeinate -i`）、拉起 PC 虚拟机并打开 `HarmonyDesktop.app` |

---

## 3. 核心工程突破与已修复问题

### 3.1 Apple Silicon Metal (Mesa Venus) 图形栈与显存泄漏修复
- **外部内存桥接与回退**：将 OHOS NativeBuffer / `dma-buf` 导出至 Mesa `libvulkan_virtio.so`（Venus），在无法建立 Venus 会话时自动回退至软件 SwiftShader。
- **ASTC 纹理禁用（消除亮紫色块）**：屏蔽硬件不支持的 ASTC 纹理格式，消除桌面/组件亮紫色（`#FF00FF`）占位贴图。
- **O(1) per-inode 非 dedicated `VkDeviceMemory` 复用池**：解决高频创建/销毁 `VkImage` 导致的 `IOAccelerator (graphics)` 显存泄漏（修复前约 `+1.88 GB/60s`，长时运行可涨至 `3.3 GB`），采用 `inoToPool` + `boundImages`/`freeRequested` 引用计数实现安全复用与回收。
- **`PRESENT_SRC_KHR` / `SHARED_PRESENT_KHR` → `GENERAL` 布局改写**：在 `vkCmdPipelineBarrier(2)` 与 `vkCreateRenderPass(2)` 中统一改写布局，修复 `libvulkan_virtio.so` 内部 `vn_cmd_fix_image_memory_barrier_common` 的 `assert(img->wsi.is_wsi)` 崩溃，使浏览器等 ArkWeb 应用恢复正常 60 FPS 网页渲染。

### 3.2 原生 macOS 客户端 (`HarmonyDesktop.app`)
- **零拷贝显示**：通过 `fb.shm` 共享内存与无锁 seqlock 读取帧缓冲（`ShmDisplayClient.swift`），经 Metal 双缓冲与单覆盖全屏三角形异步呈现（`MetalDisplayView.swift`）。
- **原生外设体验**：解决 `virtio-tablet-pci` 在鸿蒙 MMI 下无 `move` 事件、VNC 双光标与速度不一致问题，改由 `hmos-input-agent` 提供 1:1 绝对指针、触控板滚轮曲线、按住拖拽与光标形状同步。
- **窗口与剪贴板**：支持双向 UTF-8 剪贴板、全屏工具栏自动隐藏与无边框 `2560×1664` 全屏模式；静息占用约 `0% CPU / 62–86 MB RSS`。
- **可移植默认路径**：`AppDelegate.swift` 运行时自动基于 bundle 路径解析仓库根目录，避免硬编码个人目录，同时保留 `--agent-sock` / `--hdc-path` 等 CLI 参数覆盖。

### 3.3 零 root 宿主 NAT 网络 (`hmos-slirp-net`)
- 通过 Homebrew `libslirp` 桥接 QEMU `-netdev stream` Unix socket，无需 `sudo` 或 `socket_vmnet`。
- 默认网段 `10.0.2.0/24`（网关 `10.0.2.2`、DNS `10.0.2.3`、DHCP `10.0.2.15`），并内置 `slirp_add_hostfwd` 将 `127.0.0.1:5555` 转发至客体 `10.0.2.15:5555` 供 `hdc` 直连。
- 实测支持 HTTP/HTTPS 访问与 `hdc` 连接，静息占用约 `0% CPU / 3.9 MB RSS`。

### 3.4 自定义 `virglrenderer` (1.3.0) macOS Venus 关键补丁说明
为便于后续从上游 `virglrenderer 1.3.0` 源码重编，以下记录了本地动态库中包含的 10 项关键修复点（不包含厂商或完整源码镜像）：
1. 销毁上下文/渲染器时正确释放 `renderer_mutex`；
2. 在 macOS Objective-C 调用路径补齐 `@autoreleasepool`，防止对象持续累积；
3. 修复 `vkr_allocator` 解除映射（unmap）与互斥锁配对；
4. 修复 2 处 mutex UAF（释放后使用）；
5. 新增 `hmos_fb_shm_publish` 无锁 seqlock 共享内存发布路径；
6. 帧缓冲拷贝游标优化为 `O(bh + iov_cnt)`；
7. 在 `vkr_ring_relax` 引入退避逻辑，降低空转 CPU 占用；
8. 修正 socket EOF 与错误状态判断优先级；
9. 修正 `vkr_physical_device` 二级指针传递问题；
10. 配合 Metal/KosmicKrisp 后端完成 Venus 协议兼容调整。

---

## 4. 构建与使用指南

### 前置依赖
- macOS arm64（Apple Silicon）
- Homebrew 依赖：`qemu`、`libslirp`
- （可选，仅编译客体二进制时需要）OpenHarmony Native SDK（通过 `HMOS7_SDK_NATIVE` 指定或放在 `.cache/ohos-sdk/native`）
- （可选，开启 Venus 加速时需要）自行构建的 Venus 版 QEMU 与 `libvirglrenderer.1.dylib`，以及客体 `libvulkan_virtio.so` 与 PC `donor` 镜像

### 编译辅助工具与原生客户端
```bash
./scripts/build-pc-tools.sh
```
将按本机环境自动构建：
- `bin/HarmonyDesktop.app`（Swift + Metal + AppKit）
- `bin/hmos-slirp-net`（若检测到 `/opt/homebrew/opt/libslirp`）
- `build/pc-out/{libEGL_impl.so,hmos-input-agent,hmos-clip}`（若检测到 OHOS SDK）

### 启动 PC 桌面（Venus 模式）
```bash
HMOS7_GPU=venus ./scripts/launch-pc-desktop.sh
```
常用环境变量：
- `HMOS7_WIDTH` / `HMOS7_HEIGHT`：分辨率（默认 `1408×880`；传 `HMOS7_RES=1664` 可切至 `1664×1040`）
- `HMOS7_SMP`：vCPU 核数（默认 `4`）
- `HMOS7_MEMORY`：内存 MB（默认 `5120`）
- `HMOS7_HDC_PORT`：宿主 `hdc` 转发端口（默认 `5555`）

### 跳过首次 OOBE 向导说明
`pc-initrd/pc-init/qemu_pc_skip.cfg` 与 `pc-initrd/qemu_pc.para` 会在启动早期预置参数并隐藏向导应用。若新建 `instances/pc/userdata.img`，仍需在客体 `com.ohos.settingsdata` 停止状态下，向 `settingsdata.db` 的 `SETTINGSDATA` 表写入 `device_provisioned=1` 与 `user_setup_complete=1`（并删除同级 `-wal`/`-shm` 文件）。

---

## 5. 已知问题与待办

1. **浏览器地址栏角落偶发灰三角闪烁**：右上到左下方向的局部对角线渲染瑕疵位于客体/Venus/KosmicKrisp 渲染管线内，而非 `HarmonyDesktop.app` 显示层。
2. **壁纸/主题切换与 `long_take` 清理待复验**：`pc-initrd/pc-prep.sh` 已移除 `{a,b}/system/long_take/` 并完成 initramfs 打包，但后续因宿主休眠中断，尚未完成重启后的桌面视觉复验。
3. **外部构建产物未入库**：`libvirglrenderer.1.dylib` 与客体 `libvulkan_virtio.so` 体积较大且依赖本地工具链，未纳入 git 仓库。
4. **宿主休眠影响客体时钟**：长时间运行建议保持 `caffeinate -i`（`launch-pc-desktop.sh` 已默认拉起）。
