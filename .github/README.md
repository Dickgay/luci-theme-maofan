# MaoFan（猫点饭）· ImmortalWrt 原生 APK

本仓库 Fork 自 [huladabang/luci-theme-maofan](https://github.com/huladabang/luci-theme-maofan)，专门为 ImmortalWrt 打包原生 APK。一个 `luci-maofan-bundle` 包包含 MaoFan 主题、家庭网络仪表盘、流量采集服务和 STUN 工具。

当前构建目标为 **ImmortalWrt 25.12.2 · x86/64**。其他固件或架构请先确认兼容性。项目功能和界面预览见 [上游文档](../README.md)。

## 安装

1. 从 [GitHub Releases](https://github.com/Dickgay/luci-theme-maofan/releases) 下载同一次发布中的 `luci-maofan-bundle-*.apk`、`maofan-*-apk.pem` 和 `SHA256SUMS`。用校验文件核对 APK 和公钥的 SHA-256。
2. **先导入公钥**。用路由器上已有的网页文件管理器，将下载的 `.pem` 公钥文件放到 `/etc/apk/keys/`。标准 LuCI 的「配置 apk」只编辑软件源，没有公钥导入入口。若设备没有网页文件管理器，可通过 SCP 或 SSH 将公钥复制到上述目录。
3. **再安装 APK**。在 LuCI 打开「系统 → 软件包」，更新软件包列表后，点击「上传软件包…」，选择下载的 `.apk` 并确认安装。保持签名校验开启。
4. 刷新 LuCI。如主题未切换，在「系统 → 系统 → 语言和界面」选择 MaoFan。

发布版公钥与同一 Release 中的安装包配套。重新安装时请使用对应版本的公钥。

## 固件集成

在相同版本和架构的 ImmortalWrt ImageBuilder 中，将 `.apk` 放进 `packages/`，将发布公钥放进 `keys/`，并在 `PACKAGES` 中加入 `luci-maofan-bundle`。需要将公钥保留在成品固件中时，同时把它放进自定义文件树的 `etc/apk/keys/`。
