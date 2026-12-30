# MU1101 本地开发与打包说明

基于 `CorsairCat/mhi2-pcm4-carplay-alt-cluster` `v0.8.0-rc4`（`6890b40`）建立的 MU1101（`MHI2_CN_POG11_P1101`）专属定制分支（`mu1101-custom`）。

## 目录说明
- `private/`（已 `.gitignore`，绝不入库）：
  - `private/releases/mu1101-v0.8.0-rc4-base-sd.zip`：由 GitHub 官方 `v0.8.0-rc4` 通用卡激活得到的 MU1101 底包
  - `private/releases/...`：16 个经 SHA256 校验的 `v0.8.0-rc4` 预编译基线组件
  - `private/gpl-work/`：`assemble-gpl.sh` 拼装出的完整可编译源码树（`hook-tree` / `daemon-tree` / `si-tree`）
  - `private/dist/`：本地打包输出的 MU1101 SD 卡 zip
- `../private/stock-mu1101/`：本车 `PCM4.zip` 解出的原厂固件与反编译 `stock.jar`（31,078 类）
- `../tools-cache/`：ASM 9.7、`jxe2jar`、`mib2q-carplay-rgi`、`qnx65-armv7-toolchain`

## 常用命令
```bash
# 1. 打包 MU1101 专属 SD 卡（带完整 GEM/ELF/Java/SHA256 门禁校验）
bash local-mu1101/pack-mu1101.sh

# 2. 离线拼装 hook / daemon / si-adapter 完整源码树到 private/gpl-work/
bash local-mu1101/assemble-gpl.sh

# 3. 按需单独重编对应二进制（均在本地 Docker QNX 6.5 工具链中完成）
bash local-mu1101/build-si.sh       # libsi_adapter.so (C)
bash local-mu1101/build-hook.sh     # libcarplay_hook.so (C)
bash local-mu1101/build-daemon.sh   # wireless-daemon (Rust)
```
