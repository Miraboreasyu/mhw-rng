# SharpPluginLoader (`winmm.dll`) WndProc Re-Subclassing Fix

简体中文 | English

---

## 问题与原理 / Root Cause & Fix

当游戏中同时使用 **SharpPluginLoader (`winmm.dll`)** 与会在运行期子类化游戏窗口过程 (`GWLP_WNDPROC`) 的叠加层模组（例如 `mhw_rng.dll`、Better-IN-Q 等）时：

- 返回标题画面（或切换显示模式）触发 DXGI `ResizeBuffers` 后，SharpPluginLoader 会重新执行 `InitializeD3D12` / `InitializeD3D11`。
- 原版 `winmm.dll` 只检查当前链头是否等于自身的 `WndProc`；一旦被其他叠加层压在下方，就会再次调用 `SetWindowLongPtrW` 并覆写其保存的前驱指针 `m_origWndProc`，使窗口过程链陷入死环，导致游戏原版 `Global::WndProc`（以及命令行终端 `ConsoleWndProc`）被环路保护机制永久跳过，引发返回标题后游戏输入法、终端输入法与普通字母键盘输入同时失效。

本目录下的 `winmm.dll` 对两处重挂逻辑做了最小字节补丁，仅在 `m_origWndProc == nullptr` 时才首次接管窗口过程：

- **D3D12 (`InitializeD3D12`) @ `RVA 0x48E0B`**: 原地替换为 `cmp qword ptr [rbx+498h], 0; jne 0x48E46`，若已保存前驱则跳过 `SetWindowLongPtrW`。
- **D3D11 (`InitializeD3D11`) @ `RVA 0x49209 -> 0x92EE0`**: 跳转至 `.text` 尾部空隙桩执行 `cmp qword ptr [rdi+498h], 0; jne 0x92F0A`，同等保护 D3D11 路径。

---

## 校验与安装 / Checksums & Installation

- **Original `winmm.dll` SHA256**: `0B0780C757EBE2D2EA25B43EFC5E9063C1FF47174201E819585F413CD2DA4BFD`
- **Patched `winmm.dll` SHA256**: `64DAAE7CC00EC2ADA0113EDEE1B95A551383968212E4C2E85EFFFFB8402CED34`

使用前提：目标机器已安装与此补丁匹配的 SharpPluginLoader，且游戏根目录原本就有 SPL 的 `winmm.dll`。将本 DLL 放在游戏根目录会覆盖该代理；它不是 MIRA 的依赖，也不是 Stracker's Loader 的替代品。没有 SPL、SPL 版本不匹配、或安装了其它 `winmm.dll` 代理时，不要安装本文件。若缺少 SPL 自带的 `nativePC/plugins/CSharp/Loader` 文件或兼容 .NET Runtime，本补丁不会补齐这些组件，SPL 自身可能无法完成初始化。

如果此前使用旧版 MIRA 发布包并把此代理解压到 Stracker-only 安装，请先退出游戏并从游戏根目录移除这个旧的 MIRA 附带 `winmm.dll`，再安装不含该代理的标准 MIRA 包；不要删除由其它 Mod/加载器提供且仍在使用的代理文件。

常规 MIRA release zip 默认不包含此 DLL，避免 Stracker-only 玩家意外覆盖/引入 `winmm.dll` 代理。仅在确认目标安装使用兼容 SPL 时，才通过 `python tools/package_release.py --include-spl-winmm --out <zip路径>` 生成附带补丁 DLL 的包。普通 `--check` 只校验 MIRA runtime 文件；需要校验 SPL 变体时使用 `--check --include-spl-winmm`。
