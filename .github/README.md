# MaoFan（猫点饭）· ImmortalWrt 原生 APK

本仓库 Fork 自 [huladabang/luci-theme-maofan](https://github.com/huladabang/luci-theme-maofan)，专门为 ImmortalWrt 打包原生 APK。一个 `luci-maofan-bundle` 包包含 MaoFan 主题、家庭网络仪表盘、流量采集服务和 STUN 工具。

构建目标为 **ImmortalWrt 正式版 · x86/64**，具体兼容版本以 Release 标签为准。默认分支 `apk-build` 存放 APK 打包配置。GitHub Actions 每 6 小时把 [`main`](https://github.com/Dickgay/luci-theme-maofan/tree/main) 快进到上游 `main`，并直接使用上游正式版标签为最新正式版 ImmortalWrt 编译、签名和验证 APK。项目功能和界面预览见 [上游文档](https://github.com/huladabang/luci-theme-maofan#readme)。

## 安装

以下菜单和按钮已按 LuCI `c84adb9` 源码核对。导入公钥和安装 APK 均可在 LuCI 网页完成。

1. 从 [GitHub Releases](https://github.com/Dickgay/luci-theme-maofan/releases) 下载同一次发布中的 `luci-maofan-bundle-*.apk`、`maofan-*-apk.pem` 和 `SHA256SUMS`。用校验文件核对 APK 和公钥的 SHA-256。
2. **先在 LuCI 导入签名公钥**。用路由器管理员账号登录，打开「系统 → 管理权」，选择页面顶部的「软件包仓库公钥」标签（英文界面为 **System → Administration → Repo Public Keys**）。也可以用同一路由器地址打开 `/cgi-bin/luci/admin/system/admin/repokeys`。该入口由 `luci-mod-system` 提供，需有公钥管理写入权限才能添加。
   - 用文本编辑器打开下载的 `maofan-*-apk.pem`，复制完整内容，包括 `-----BEGIN PUBLIC KEY-----` 和 `-----END PUBLIC KEY-----` 两行。
   - 粘贴到页面下方的输入框，点击「添加密钥」（**Add key**）。LuCI 会直接将公钥保存到 `/etc/apk/keys/` 并重新载入页面。确认列表里出现对应公钥即可继续，无需另点「保存并应用」。粘贴导入时，文件名显示为 `key_*.pem`。
3. **再安装 APK**。在「系统 → 软件包」（**System → Software**）点击「上传软件包…」（**Upload Package…**），选中下载的 `.apk` 并上传，在「手动安装软件包」对话框中点击「安装」。保持签名校验开启。如需刷新依赖列表，可先点「更新列表…」。
4. 刷新 LuCI。如主题未切换，在「系统 → 系统 → 语言和界面」选择 MaoFan。

## 更新

已安装 `1.2.0-r2` 或更高版本时，在 MaoFan **设置 → 检查更新** 中查看适用于当前 ImmortalWrt 的新版。选择 **立即在线升级** 后，路由器会从本仓库的 Release 下载 APK，校验文件和签名，再用 APK 包管理器安装。检查和下载默认通过 GH-Proxy 加速，失败时回退 GitHub 直连。新版沿用同一发布公钥，首次导入后可以继续使用。

从 `1.2.0-r1` 或更早版本迁移时，先按上面的 LuCI 流程导入新版签名公钥并手动上传一次新版 APK。Release 页面也保留了 APK、公钥和校验文件，供手动安装。

## 固件集成

在相同版本和架构的 ImmortalWrt ImageBuilder 中，将 `.apk` 放进 `packages/`，将发布公钥放进 `keys/`，并在 `PACKAGES` 中加入 `luci-maofan-bundle`。需要将公钥保留在成品固件中时，同时把它放进自定义文件树的 `etc/apk/keys/`。
