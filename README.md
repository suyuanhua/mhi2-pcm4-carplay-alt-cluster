# Porsche PCM4 Wireless CarPlay and Cluster Projection (MU1101 Fork)

> [!IMPORTANT]
> **Single-firmware fork — `MU1101` (`MHI2_CN_POG11_P1101`) only.**
> This repository is a personal fork of [CorsairCat/mhi2-pcm4-carplay-alt-cluster](https://github.com/CorsairCat/mhi2-pcm4-carplay-alt-cluster) (branch `mu1101-custom`, based on upstream `v0.8.0`), built and maintained **only for CN-market PCM 4.0 `MU1101` (`MHI2_CN_POG11_P1101`)**.
> - Other firmware profiles (`MU0815`, `MU0816`, `MU0818`, `MU1022`, `MU1302`, `MU1394`, `MU1476`, `MU1502`) are **not built, packaged, or supported** in this fork.
> - `master` stays synced with upstream; all MU1101 customizations live on `mu1101-custom`.
> - If your car runs any other firmware (or you want universal multi-MU releases and porting support), please use the upstream project: [CorsairCat/mhi2-pcm4-carplay-alt-cluster](https://github.com/CorsairCat/mhi2-pcm4-carplay-alt-cluster).
>
> **本仓库为仅针对 `MU1101`（`MHI2_CN_POG11_P1101`）的个人定制分支（`mu1101-custom`）**，基于上游 [CorsairCat/mhi2-pcm4-carplay-alt-cluster](https://github.com/CorsairCat/mhi2-pcm4-carplay-alt-cluster) `v0.8.0` 正式版派生（`master` 分支保持与上游同步）。本分支不再构建、打包或维护其他 MU 版本（`MU0815` / `MU0816` / `MU0818` / `MU1022` / `MU1302` / `MU1394` / `MU1476` / `MU1502`）；其他固件车主请直接使用上游仓库。

> [!WARNING]
> **MU1101 with a patched `smartphone_integrator`? Enable CarPlay with M.I.B. (`FEC 00060800`) first.**
> Many CN MU1101 units had CarPlay enabled via a third-party patch in `smartphone_integrator` that forces every FEC to read as granted. Since upstream `v0.8.0-rc4`, wireless CarPlay uses a copy built from the **stock** `smartphone_integrator` without that patch.
> - The installer still accepts both stock and known-patched MU1101 files (printing a warning on the patched one).
> - If CarPlay on your unit only works through that patch, wireless CarPlay will be refused until CarPlay is properly enabled via **GEM > m.i.b. > add FECs / CP/AA coding** (FEC `00060800`; [guide](https://stormeye818.github.io/porsche-carplay-tool/)).
> - Wired CarPlay keeps your original file, and **Restore stock** restores all original files (including `uaputl`).
>
> **如果您的 MU1101 车机是通过第三方修改版 `smartphone_integrator`（强制绕过 FEC）开通的 CarPlay：** 请先通过 M.I.B. 正式开通 CarPlay（FEC `00060800`）。自 `v0.8.0-rc4` 起无线版使用由原厂文件生成的 `smartphone_integrator`，未正式开通 FEC 的车辆无线 CarPlay 会被拒绝；有线 CarPlay 保留原文件不受影响。

> [!CAUTION]
> **本项目是 GPL-3.0 自由软件，完整源代码公开免费。**
> 无论原样分发，还是修改界面/名称后分发，都必须遵守 GPL-3.0 并提供完整源代码（含 [`gpl-source/`](gpl-source/README.md)）。本仓库不包含任何保时捷、Harman、Apple 或 QNX 原厂固件、私有备份及车辆设备信息。

## Supported Firmware

Only one firmware profile is built and verified on the `mu1101-custom` branch:

| Region | PCM4 Firmware (SW Train / MU) | Status in this fork |
| --- | --- | --- |
| CN | `MHI2_CN_POG11_P1101` / `MU1101` | Maintained & car-tested (base: upstream `v0.8.2` + `v0.8.3` branch) |

Every card still checks the unit's exact firmware hashes before touching any file and refuses with zero changes on any mismatch.

## Changes vs Upstream `v0.8.2` / `v0.8.3`

- Includes all upstream `v0.8.2` + `v0.8.3` improvements:
  - `btstack` graft `f5668610`: reads daemon frames while a send is in flight and closes a wedged RFCOMM send after 5 s (`TX_TIMEOUT_SECONDS`).
  - Wired `0x4E0E` Bluetooth address capture (`libpcm4-iap2-rgd.so` + `usb_phone.rs`): unplugging USB dials the phone that was plugged in, plus wired cluster turn-by-turn RGD fixes.
  - `libpcm4-mdns-guard.so`, `pcm4ac-carplay-cleanup.sh`, `runtime.sh` auto-restart on unexpected runtime exit, and `wireless-daemon` signal-sender logging (`SIGPIPE` ignored).
- **MU1101-custom fixes & diagnostics on top:**
  - **`wireless_runtime` (`gpl-source/wireless-runtime/wireless_runtime.c`)**: in `si_mode`, when the owned `mdnsd` child is still alive (`!reaped`) but `/var/run/mdnsd/mdnsd` IPC is lost (`ready == 2`, e.g. after wired `dio_manager`'s own `mdnsd` exits), stop the stale child and cleanly restart `mdnsd` instead of killing `wireless-daemon` with `exit=1`.
  - **`runtime.sh` orphan `mdnsd` reaper**: once `carplay0` is torn down, `SIGKILL` any orphan wired `mdnsd` (`ppid != wireless_runtime`) and smoothly restart the managed `mdnsd` when idle so a single healthy `mdnsd` owns `/var/run/mdnsd` IPC and UDP 5353 exclusively.
  - **`wireless-daemon` TCP RST fallback (`lib.rs`, `main.rs`)**: if `TYPE_DISCONNECTED` ever goes unacknowledged for 8 s with no active session, abort the local bridge socket with QNX `SO_LINGER {1, 0}` TCP RST as a belt-and-suspenders recovery path.
  - **`collect-evidence.sh`**: adds read-only, MAC/name-redacted `mdns-net.txt` diagnostics.
  - **MU1101 local build & packaging workflow** (`local-mu1101/`): build scripts for `hook`, `si-adapter`, `daemon`, `wireless_runtime`, and standalone MU1101 SD card packaging.

## Local Build & Packaging (MU1101)

All OEM firmware exports, downloaded GitHub release base cards, compiled local outputs, and vehicle logs are kept strictly local under `.gitignore`d `private/` and are **never committed**.

See [`local-mu1101/README.md`](local-mu1101/README.md) for exact commands:

```sh
# 1. Assemble GPL component trees (hook / daemon / si-adapter) into private/gpl-work/
bash local-mu1101/assemble-gpl.sh

# 2. Rebuild individual components in the QNX 6.5 ARMv7 Docker toolchain as needed
bash local-mu1101/build-hook.sh     # libcarplay_hook.so (C)
bash local-mu1101/build-si.sh       # libsi_adapter.so (C)
bash local-mu1101/build-daemon.sh   # wireless-daemon (Rust)

# 3. Package a verified standalone MU1101 SD card into private/dist/
bash local-mu1101/pack-mu1101.sh
```

## Install & Restore (MU1101)

Requires the M.I.B. Green Engineering Menu (GEM). Keep the engine running or a charger connected during every install/restore action.

1. Extract the packaged MU1101 SD card zip to the root of a FAT32 SD card and insert it into **SD1**.
2. In GEM, run **PCM4_CarPlay_Advanced → Check firmware profile** and verify `mu1101` is detected.
3. Back up first (**PCM4_CarPlay → Back up CarPlay recovery files**) if you haven't already.
4. Make sure car Wi‑Fi is enabled (**PHONE → OPT → Set phone → Wi‑Fi settings**), then run **Install or upgrade CarPlay** and restart the PCM (**Advanced → Reboot PCM** or hold power).
5. **Restore / Downgrade note:** **Restore stock** (or the standalone restore card) restores every modified file, including the patched `uaputl` introduced in `0.8.0`. If you ever downgrade from `0.8.x` back to `0.7.x`, run **Restore stock** and restart first before installing `0.7.x`.

## References and Acknowledgements

This fork builds directly on the work of the upstream project and its references:

| Reference | Contribution |
| --- | --- |
| [CorsairCat/mhi2-pcm4-carplay-alt-cluster](https://github.com/CorsairCat/mhi2-pcm4-carplay-alt-cluster) | Upstream Porsche PCM4 wireless CarPlay, cluster projection, turn-by-turn guidance, HMI settings page, and MU1101 port |
| [luka-dev/mib2q-carplay-rgi](https://github.com/luka-dev/mib2q-carplay-rgi) | Upstream Audi MHI2Q wireless CarPlay hook, daemon, SI adapter, and route guidance (GPL-3.0) |
| [luka-dev/qnx65-armv7-toolchain](https://github.com/luka-dev/qnx65-armv7-toolchain) | QNX 6.5 ARMv7 C/C++ and Rust Docker cross-compilation toolchain |
| [aberbic/Audi-MHI2-Virtual-Cockpit-Altscreen-CarPlay-AndroidAuto](https://github.com/aberbic/Audi-MHI2-Virtual-Cockpit-Altscreen-CarPlay-AndroidAuto) | Primary architectural reference for auxiliary CarPlay stream and Tegra cluster rendering |
| [Mr-MIBonk/M.I.B._More-Incredible-Bash](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash) | SD launcher, GEM script framework, and FEC coding |

This project is independent of Porsche, Audi, Volkswagen, Apple, and Harman.

## License

<<<<<<< HEAD
Project code is licensed under the **GNU General Public License, version 3 only (SPDX: GPL-3.0-only)**; see [LICENSE](LICENSE) and [NOTICE.md](NOTICE.md). This license grants no rights to Porsche, Harman, Apple, or QNX firmware, libraries, or OEM classes.
=======
Project code is licensed under the **GNU General Public License, version 3 only
(SPDX: GPL-3.0-only)**; see [LICENSE](LICENSE). Copyright 2026 the project
contributors. See [NOTICE.md](NOTICE.md) for upstream references and
attribution. Third-party notices and licenses still apply. This license grants
no rights to Porsche, Harman, Apple or QNX firmware, libraries or OEM classes.

[latest-release]: https://github.com/CorsairCat/mhi2-pcm4-carplay-alt-cluster/releases/latest
[wireless-release]: https://github.com/CorsairCat/mhi2-pcm4-carplay-alt-cluster/releases/tag/v0.8.3
[export-tool]: https://github.com/CorsairCat/mhi2-pcm4-carplay-alt-cluster/releases/download/v0.4.2/pcm4-export-porting-tool-v0.4.2-sd.zip
>>>>>>> upstream/daemon-restart-mdns-cleanup
