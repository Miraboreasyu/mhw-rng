# `mhw_rng` Maintenance, Console & Testing Manual

Operational reference for AI harnesses and maintainers modifying the **MIRA microkernel (`mhw_rng.dll`)**, its **in-game DX11/DX12 overlay terminal & IME pipeline**, **SharpPluginLoader compatibility**, **the 6 official plugins**, or the **offline test & release suite**.

---

> [!TIP]
> **Reverse-Engineering Database Prerequisite**: Microkernel maintenance, hook verification, struct/offset updates, and offline machine-code tests (`MHW_TEXT_BIN`) are significantly faster and safer when paired with a **queryable reverse-engineering database** (such as an indexed SQLite/MCP symbol & xref database, a Ghidra project, and an unpacked `15.23` `.text` segment dump). Before manually disassembling or scanning binaries for new RVAs/layouts, **ask the user upfront** whether local RE query tools, databases, or unpacked binary dumps are already available in their workspace.

## 1. Microkernel File Map (`src/` & `include/`)

| File | Responsibility & Key Symbols |
| :--- | :--- |
| [`include/mhw_rng_api.h`](../include/mhw_rng_api.h) | SDK v3.7 (`kMhwRngApiVersion = 3`), `MhwRngDrawContext`, `MhwRngCallerRegs` (`0x80` bytes incl. `xmm6/7`), `MhwRngHostApi` (incl. v3.5 tick/event/service registry, v3.6 entropy seed & quest auto-reseed/lock, and v3.7 `PushThreadFastBypass` / `PopThreadFastBypass`). Must stay ABI backwards-compatible (`structSize` checks). |
| [`include/mhw_rng_math.h`](../include/mhw_rng_math.h) / [`mhw_1523_world.h`](../include/mhw_1523_world.h) / [`mhw_world_api.h`](../include/mhw_world_api.h) / [`mhw_catalog_api.h`](../include/mhw_catalog_api.h) / [`mhw_thk_api.h`](../include/mhw_thk_api.h) / [`mhw_crit_api.h`](../include/mhw_crit_api.h) | Header-only Companion SDK providing shared SEH readers, IEEE-754 interval helpers, verified 15.23 offsets, and `"mhw.world"` (incl. `SyncBaseline`), `"mhw.catalog"`, `"mhw.thk"` (incl. `CaptureRuntimeBlob` / `RestoreRuntimeBlob`), and `"mhw.crit"` (incl. `CaptureRuntimeBlob` / `RestoreRuntimeBlob`) service ABIs. |
| [`world/world_plugin.cpp`](../world/world_plugin.cpp) | Built-in core service provider `mhw_world.dll`: polls 15.23 world state via `RegisterMainThreadTick`, serves `"mhw.world"` v1 (incl. `SyncBaseline` for TAS rewind), emits `"mhw.world.*"` events, drains HUD popups via `DisplayPopup`, and exposes `$rng world`. |
| [`src/mhw_addresses.h`](../src/mhw_addresses.h) | Verified MHW `15.23` RVAs (`ImageBase = 0x140000000`): 10 PRNG entry RVAs & exact expected prologue byte arrays (`kPrologueMtRandomNrand`, etc.), `MtRandom::sInstance` (`0x3FDEBD8`), `sChat::DispatchChatEntry` (`0x1A51A40`) / `sChat::move` (`0x1A511F0`), `cD3DRender::present` (`0x23AA290`), `sKeyboard::move` (`0x22E74F0`), `uMhGUI::moveAfter` (`0x1FB72D0`), `Global::WndProc` (`0x047FD50`), `sAppExt` (`0x51C5320`), `sMhNetwork` (`0x51C46B8`), and 31 `IsSaveSeedProtectedRva` save-persisted seed RVAs. |
| [`src/hook.h`](../src/hook.h) / [`src/hook.cpp`](../src/hook.cpp) | Strict W^X 64 KB (`16 x 4 KB`) trampoline arena within `+-2 GB` of `MonsterHunterWorld.exe`. `InitArena`, `PrepareDetour`, `SealAndActivateAll`, `InstallStandaloneDetour5`, `WasUnchainedOverwrite5`, `RemoveAllHooks`. Automatically relocates displaced `E8 rel32` instructions and chains onto existing `E9` hooks (`mhw_hfi.dll`, etc.). |
| [`src/rng_trampolines.asm`](../src/rng_trampolines.asm) | MASM x64 thunks (`MhwRngAsm_*`) preserving caller non-volatile GPRs + `XMM6/7` + `_AddressOfReturnAddress()` before calling C++ `rng::*` handlers. **Do NOT reorder `MhwRngCallerRegs` without updating this file.** |
| [`src/rng_engine.h`](../src/rng_engine.h) / [`src/rng_engine.cpp`](../src/rng_engine.cpp) | 16,384-slot open-addressing hash table (`Slot[(condId << 32) | rva]`), `SplitMix64` + `StepMhwXorshift128`, 8 built-in transparent wrappers + custom `RegisterTransparentWrapper`, immutable `RvaHookChain` (max 8 hooks/RVA) + 64 cache-line-aligned in-flight shards (`g_inFlightShards[64]`), SEH `.pdata` `CaptureCallerRvas`, `'MRSS'` v2 CRC32 binary `StateBlob` snapshots, 512-entry `g_instanceTags` with `O(1)` `g_instanceTagCount` short-circuit, v3.6 CSPRNG entropy & quest auto-reseed, and v3.7 TLS fast-bypass (`Push/PopThreadFastBypass`). |
| [`src/plugin_host.h`](../src/plugin_host.h) / [`src/plugin_host.cpp`](../src/plugin_host.cpp) | Shadow-copy loader (`.hotload\<name>.<gen>.<pid>.dll`), `[a-z_]` 1..24 `shortName` validation + collision auto-suffixing, 2-level lock hierarchy (`g_lifecycleMx` recursive -> `g_registryMx` leaf), command/completer/meta/i18n/tick/event/service registries, atomic service lease drain on unload, `g_autoReseedSuppressors` per-plugin seed-lock tracking, async `sChat::move` queue. |
| [`src/command_router.h`](../src/command_router.h) / [`src/command_router.cpp`](../src/command_router.cpp) | `$rng` / `$rng_<subcmd>` parser, built-in commands (`status`, `help`, `selective`, `on`, `observe`, `off`, `seed [<u64>\|random\|auto]`, `reset`, `save`/`restore`/`saves`, `plugins`/`load`/`unload`/`reload`, `lang`, `chat`, `exec`, `raw*`, `clearall`), script executor (`#`/`;`/`//` comments, recursion limit). |
| [`src/console_core.h`](../src/console_core.h) / [`src/console_core.cpp`](../src/console_core.cpp) | Pure-logic UTF-8 terminal core: scrollback ring (`OutputLine`), readline editing (`Ctrl+A/E/B/F/W/U/K/Y/L/C/V/R`), command history, dynamic `Tab`/`Shift+Tab` completion across core + plugin completers, UTF-16 IME composition & candidate page state (`ConsoleSnapshot`). Independently unit-tested offline! |
| [`src/console_overlay.h`](../src/console_overlay.h) / [`src/console_overlay.cpp`](../src/console_overlay.cpp) | DirectX 11 & DirectX 12 runtime overlay renderer (SDR / HDR10 ST.2084 PQ / scRGB), GDI/DirectWrite glyph atlas with full CJK & IME candidate strip rendering, mouse drag/double-click/triple-click selection & clipboard copy, and overlay post-pass. Zero blocking calls during `OnPresent`. |
| [`src/audio_mark.h`](../src/audio_mark.h) / [`src/audio_mark.cpp`](../src/audio_mark.cpp) | WASAPI COM VTable post-pass (`IAudioClient::Initialize`/`GetService` + `IAudioRenderClient::GetBuffer`/`ReleaseBuffer`, Float32 & Int16 interleaved, bit-exact idle fast path, SRWLock + `g_inFlight` drain on shutdown). |
| [`src/hud_mark.h`](../src/hud_mark.h) / [`src/hud_mark.cpp`](../src/hud_mark.cpp) | `uMhGUI::moveAfter` (`0x1FB72D0`) ultrawide HUD layout adaptation (`ItemWindow`, `RingShortcut`, `RingShortcutPC` using `sMhRender` aspect ratio & `sMhGUI` wide UI margin) with reversible transform restore. |
| [`src/peer_beacon.h`](../src/peer_beacon.h) / [`src/peer_beacon.cpp`](../src/peer_beacon.cpp) | Auxiliary session state synchronization (`sMhNetwork` / `sPlayer` / `sQuest`), Option B remote-peer gate (`HasRemotePlayer()`), and frame builders. |
| [`src/log_config.h`](../src/log_config.h) / [`src/log_config.cpp`](../src/log_config.cpp) | INI parser (`mhw_rng.ini`), `mhw_rng.log` thread-safe logger, `[SlotOverrides]` parser. |
| [`src/dllmain.cpp`](../src/dllmain.cpp) | 3-phase `InitWorker`, `cD3DRender::present`, `sChat::DispatchChatEntry` / `sChat::move`, `sKeyboard::move` (including `DispatchMainThreadTicks()`), `uMhGUI::moveAfter`, WASAPI `audio_mark` lifecycle, and `ConsoleWndProc` (`GWLP_WNDPROC` subclassing + IME `WM_IME_*` + `ImmGetCompositionStringW` / `ImmGetCandidateListW` handling). |

---

## 2. In-Game Terminal, IME & SharpPluginLoader Coexistence

When maintaining `dllmain.cpp`, `console_core.cpp`, or `console_overlay.cpp`, preserve these critical behaviors:

1. **Hotkey & Input Isolation**:
   - Console toggles via `` ` `` / `~` (`KeyToggleConsole` in `mhw_rng.ini`). Opening clears `sKeyboard` state to avoid stray game inputs; when open, `ConsoleWndProc` consumes keyboard, `WM_CHAR`, `WM_IME_*`, and mouse events inside the overlay rectangle.
2. **Inline CJK IME Support**:
   - `ConsoleWndProc` intercepts `WM_IME_STARTCOMPOSITION`, `WM_IME_COMPOSITION` (`GCS_COMPSTR`, `GCS_CURSORPOS`, `GCS_RESULTSTR`), `WM_IME_ENDCOMPOSITION`, and `WM_IME_NOTIFY` (`IMN_OPENCANDIDATE`, `IMN_CHANGECANDIDATE`, `IMN_CLOSECANDIDATE`, `IMN_SETOPENSTATUS`).
   - Do **not** let `WM_IME_SETCONTEXT` suppress candidate state needed by custom composition, and always update `ImmSetCompositionWindow` via `console_overlay::GetInputCaretClientPos` so the OS IME anchors near the terminal prompt.
3. **Optional SPL Patch [`patches/spl/winmm.dll`](../patches/spl/winmm.dll)**:
   - Unpatched SharpPluginLoader `winmm.dll` re-subclasses `GWLP_WNDPROC` during DXGI `ResizeBuffers` (e.g. Return-to-Title or fullscreen switch) whenever another mod (`mhw_rng.dll`, overlay mods) sits ahead of it in the chain, creating a circular `m_origWndProc` loop that freezes both vanilla chat IME and terminal keyboard/IME input.
   - The patched DLL (`SHA256: 64DAAE7CC00EC2ADA0113EDEE1B95A551383968212E4C2E85EFFFFB8402CED34`) guards `SetWindowLongPtrW` so `m_origWndProc` is only set once. Install it only when the target already uses a compatible SPL proxy; standard MIRA packages omit it. See [`patches/spl/README.md`](../patches/spl/README.md).

---

## 3. Official Plugins Maintenance & Git Workflow

Each official plugin under `plugins/` is an independent Git submodule:

| ShortName | Submodule Path | Upstream Repo | Notes |
| :--- | :--- | :--- | :--- |
| `size` | `plugins/size` | `Miraboreasyu/mhw-rng-size` | `2.3.0`: 71 large monsters, safe open float interval `[1, 0xFFFFFF00]`, live `cSizeTable` inverse solver (`exact`). |
| `inspector` | `plugins/inspector` | `Miraboreasyu/mhw-rng-inspector` | `2.4.0`: Static dictionary (`rng_catalog_data.inl`), `"mhw.catalog"` service, `$rng top`/`dump`/`find`/`fix`/`trace`. Safe to unload via `$rng unload inspector`. |
| `endemic` | `plugins/endemic` | `Miraboreasyu/mhw-rng-endemic` | `1.3.0`: Size/crown control + rare endemic life, Great-size fish & GL rare Moly RNG + bilingual Capcom GMD species names + `"mhw.world"` live status & popup notices. |
| `thk` | `plugins/thk` | `Miraboreasyu/mhw-rng-thk` | `1.6.0`: Generic THK node probe/counter/sequence/preset engine + `reg0..21` (`var_0..21`) register constraints + `rv0=` probe log + `fatalis_p1_nasty.txt` / `fatalis_p1_rv0_sequence.txt` + `"mhw.thk"` v1 service (`CaptureRuntimeBlob`/`RestoreRuntimeBlob`) + quest/title auto tracker reset. |
| `steam` | `plugins/steam` | `Miraboreasyu/mhw-rng-steam` | `1.3.0`: Steamworks 3-key/red/pity decoder & optional `lock`; pure direct-microkernel showcase (`mhw_rng_api.h` only). |
| `crit` | `plugins/crit` | `Miraboreasyu/mhw-rng-crit` | `1.1.0`: Pure RNG seed at `0x01F606D6` + crit evaluator detour at `0x1F51380` (`auto`/`rate`, `random`/`ratio`/`seq`/`mv_bank`/`mv_tier`/`bag`/`prd`, `autoreset [on|off]`, `"mhw.crit"` v1 service + `CaptureRuntimeBlob`/`RestoreRuntimeBlob`). |

### Editing an Official Plugin
1. If you changed [`include/mhw_rng_api.h`](../include/mhw_rng_api.h) or Companion Headers, run `sync_plugin_sdks.bat` first.
2. Edit code inside `plugins/<name>/`, run root `build.bat` (builds all 8 targets) and `run_tests.bat` (must pass Tests 1–29!).
3. **Commit order**:
   ```bash
   git -C plugins/<name> status
   git -C plugins/<name> add ... && git -C plugins/<name> commit -m "..." && git -C plugins/<name> push
   # Then in root repo:
   git add plugins/<name> ... && git commit -m "..." && git push
   ```
   *(Verify local git author identity first in every submodule and root repo.)*

---

## 4. Offline Regression Harness (`tests/test_main.cpp` + Modular Suites)

All **Test 1–29** are organized into 7 modular C++ compilation units (`test_main.cpp`, `test_kernel_core.cpp`, `test_sdk_v3.cpp`, `test_console_i18n.cpp`, `test_plugin_size_thk_steam.cpp`, `test_plugin_endemic_crit.cpp`, `test_world_e2e.cpp`) sharing [`tests/test_env.h`](../tests/test_env.h), and run **offline** against the real MHW 15.23 `.text` bytes (`text_1523.bin`, 48,304,640 B):

```bat
set MHW_TEXT_BIN=<path-to-text_1523.bin>
run_tests.bat
run_tests.bat --list
run_tests.bat --filter sdk_v37_fastbypass
```

### Coverage Summary
- **Kernel & Hook Mechanics (Tests 1–19 & 24, 26–29)**: 10 W^X detours, 8-thread contention + `Epoch` rewind, W^X unchained-overwrite recovery, 64 KB trampoline pool (`InstallStandaloneDetour5`), multi-plugin `priority` chain, `FilterVanilla` / `FilterSlot`, `ObserveOnly`, `'MRSS'` v1/v2 binary `StateBlob` snapshot/restore (incl. private instance tags), Tombstone condition slot reclamation, custom transparent wrapper unwrapping, `CaptureCallerRvas` `.pdata` unwind, private `MtRandom` instance policies, `Selective` + 31 `ProtectSaveSeeds` RVAs, shadow-copy unload/reload & drain, SDK v3.5 main-thread ticks, wildcard event bus + recursion cap, 4-thread `MhwRngServiceGuard` hot-reload stress (**Test 24**), plugin `shortName` `[a-z_]` validation & collision auto-suffixing (**Test 26**), `check`/`self_check`, Option B remote-peer gate, WASAPI audio post-pass & ultrawide `uMhGUI::moveAfter` HUD hook (**Test 27**), SDK v3.6 CSPRNG entropy seed, INI `random`/reload, quest auto-reseed & unload-safe plugin seed-locks (**Test 28**), and SDK v3.7 `O(1)` instance tags, 64-shard in-flight tracking & drain, and nested TLS fast-bypass (`src=1..6` bypassed with `sInstance` untouched, `src=7..11` still observed, **Test 29**).
- **World Service & Official Plugin Real-Machine-Code Tests**:
  - **Test 25 (`mhw_world.dll` + Companion SDK)**: synthetic 15.23 Title -> Hub -> Guiding Lands -> weather/hour -> quest restart -> Title state transitions, `SyncBaseline` silent baseline re-anchoring (TAS rewind), popup queue delivery, `"mhw.catalog"` service resolution, `crit` `autoreset on/off`, live status integration across `size`/`endemic`/`thk`/`crit`, graceful unload degradation, and `steam` minimal showcase isolation.
  - `rng_size`: Rajang / Furious Rajang (`cSizeTable` zero-weight row skip + crown control).
  - `rng_steam` (`V3-9`): real Steamworks machine code decoding & lock.
  - `rng_crit` (**Test 22**): real `0x141F51380` + `0x141F605F0` machine code (coop passthrough, `TAKEOVER` vanilla/observe passthrough, `rate`, `random`, `ratio`, `seq`, `mv_bank`, `mv_tier`, `bag`, `prd`, `"mhw.crit"` v1 service + `CaptureRuntimeBlob`/`RestoreRuntimeBlob`, hot reload).
  - `rng_endemic` (**Test 23**): real rare endemic spawn, Great fish, Guiding Lands Moly, mutual-exclusion tie-breaker, async logs, Simplified Chinese / English species selectors.
  - `rng_thk` (**Test 8**): Fatalis P1 preset, `reg0..21` constraints, `"mhw.thk"` v1 service (`GetConfigSnapshot` / `ApplyConfig` / `CaptureRuntimeBlob` / `RestoreRuntimeBlob`), and THK VM execution.
- **i18n Zero-CJK Sweep (Test 20)**: Executes `$rng lang en`, sweeps every core & official plugin command plus `$rng dump`, and fails immediately if **any** UTF-8 CJK codepoint appears in English output.
- **Console Core & Multi-Level Tab Completion (Test 21)**: Tests UTF-8 readline editing, IME composition/candidate state, history search, and exact Tab completion outputs across core & all 6 official plugins.

> Whenever adding or editing commands/strings in `src/` or any official plugin, always extend **Test 20** (`enCmds`) and **Test 21** (`checkTabComplete`) and re-run `run_tests.bat`!

---

## 5. Release Packaging Checklist (`tools/package_release.py`)

Before cutting a release zip or pushing changes:
1. Run `sync_plugin_sdks.bat && build.bat` -> verify `ALL BUILDS SUCCEEDED`.
2. Run `run_tests.bat` -> confirm `Shadow-copy loaded 7 official modules` and `ALL MICROKERNEL v3.7 & OFFICIAL PLUGIN AUDIT TESTS PASSED`.
3. Run `python tools/package_release.py --check` -> verify the 10 standard MIRA runtime entries. For an SPL-specific package, also pass `--include-spl-winmm` and verify its SHA256 (`64DAAE7CC00EC2ADA0113EDEE1B95A551383968212E4C2E85EFFFFB8402CED34`).
4. Scan tracked docs and scripts to ensure **0** local file-scheme URIs or drive-letter paths.
5. Run `python tools/package_release.py --out dist\mhw_rng-15.23.zip` -> confirm the zip contains only the 10 standard MIRA runtime files. For a separately targeted compatible SPL install, add `--include-spl-winmm` and verify the optional root `winmm.dll` checksum; do not distribute that variant as the standard MIRA package.
