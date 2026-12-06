# MaoFan（猫点饭）· ImmortalWrt 原生 APK

本仓库 Fork 自 [huladabang/luci-theme-maofan](https://github.com/huladabang/luci-theme-maofan)，专门为 ImmortalWrt 打包原生 APK。一个 `luci-maofan-bundle` 包包含 MaoFan 主题、家庭网络仪表盘、流量采集服务和 STUN 工具。

构建目标为 **ImmortalWrt 正式版 · x86/64**，具体兼容版本以 Release 标签为准。GitHub Actions 每 6 小时检查上游正式版，并为最新正式版 ImmortalWrt 编译、签名和验证 APK。项目功能和界面预览见 [上游文档](../README.md)。

## 安装

以下菜单和按钮已按 LuCI `c84adb9` 源码核对。导入公钥和安装 APK 均可在 LuCI 网页完成。

1. 从 [GitHub Releases](https://github.com/Dickgay/luci-theme-maofan/releases) 下载同一次发布中的 `luci-maofan-bundle-*.apk`、`maofan-*-apk.pem` 和 `SHA256SUMS`。用校验文件核对 APK 和公钥的 SHA-256。
2. **先在 LuCI 导入签名公钥**。用路由器管理员账号登录，打开「系统 → 管理权」，选择页面顶部的「软件包仓库公钥」标签（英文界面为 **System → Administration → Repo Public Keys**）。也可以用同一路由器地址打开 `/cgi-bin/luci/admin/system/admin/repokeys`。该入口由 `luci-mod-system` 提供，需有公钥管理写入权限才能添加。
   - 用文本编辑器打开下载的 `maofan-*-apk.pem`，复制完整内容，包括 `-----BEGIN PUBLIC KEY-----` 和 `-----END PUBLIC KEY-----` 两行。
   - 粘贴到页面下方的输入框，点击「添加密钥」（**Add key**）。LuCI 会直接将公钥保存到 `/etc/apk/keys/` 并重新载入页面。确认列表里出现对应公钥即可继续，无需另点「保存并应用」。粘贴导入时，文件名显示为 `key_*.pem`。
3. **再安装 APK**。在「系统 → 软件包」（**System → Software**）点击「上传软件包…」（**Upload Package…**），选中下载的 `.apk` 并上传，在「手动安装软件包」对话框中点击「安装」。保持签名校验开启。如需刷新依赖列表，可先点「更新列表…」。
4. 刷新 LuCI。如主题未切换，在「系统 → 系统 → 语言和界面」选择 MaoFan。

## 更新

从本仓库的 [GitHub Releases](https://github.com/Dickgay/luci-theme-maofan/releases) 下载新版 APK、同一次发布的公钥和 `SHA256SUMS`，核对后先导入新版的签名公钥，再按上面的网页流程上传安装新版 APK。签名公钥已在列表中时可直接安装。`luci-maofan-bundle` 的更新入口是本仓库 Releases。上游安装脚本和内置更新入口适用于 IPK 版。

## 固件集成

在相同版本和架构的 ImmortalWrt ImageBuilder 中，将 `.apk` 放进 `packages/`，将发布公钥放进 `keys/`，并在 `PACKAGES` 中加入 `luci-maofan-bundle`。需要将公钥保留在成品固件中时，同时把它放进自定义文件树的 `etc/apk/keys/`。
