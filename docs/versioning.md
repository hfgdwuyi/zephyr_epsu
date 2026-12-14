# 版本号规则

- 版本号在 `application/Kconfig.project` 的 `CIOS_ZHONG_FW_VERSION`，格式 `MAJOR.MINOR.PATCH`。
- **每次用户提出新的修改需求，都要同时把 PATCH 号 +1**（0.2.12 → 0.2.13 → …），
  与功能改动一起提交，方便现场区分板子上的固件。
- 版本号会出现在启动横幅（`App vX.Y.Z`）、`info` 命令和 MCUboot 镜像头里，
  因此升级后必须重新构建 + 重新签名才会生效。
