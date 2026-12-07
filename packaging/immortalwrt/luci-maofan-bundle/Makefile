include $(TOPDIR)/rules.mk

PKG_NAME:=luci-maofan-bundle
PKG_VERSION:=0.0.0
PKG_RELEASE:=1
PKG_LICENSE:=Apache-2.0
PKG_LICENSE_FILES:=LICENSE

include $(INCLUDE_DIR)/package.mk

define Package/luci-maofan-bundle
  SECTION:=luci
  CATEGORY:=LuCI
  TITLE:=MaoFan theme, dashboard, collector and NAT probe
  URL:=https://github.com/huladabang/luci-theme-maofan
  DEPENDS:=+luci-base +curl +ca-bundle +jsonfilter +ucode +ucode-mod-fs +ucode-mod-ubus +ucode-mod-uci +rpcd
endef

define Package/luci-maofan-bundle/description
  MaoFan LuCI theme and dashboard with the ucode collector and the native STUN helper.
endef

define Build/Prepare
	$(INSTALL_DIR) $(PKG_BUILD_DIR)
	$(CP) ./src/maofan-stun.c ./LICENSE $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CPPFLAGS) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) \
		-Os -Wall -Wextra -o $(PKG_BUILD_DIR)/maofan-stun $(PKG_BUILD_DIR)/maofan-stun.c
endef

define Package/luci-maofan-bundle/install
	$(INSTALL_DIR) $(1) $(1)/usr/libexec
	$(CP) ./files/. $(1)/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/maofan-stun $(1)/usr/libexec/maofan-stun
endef

define Package/luci-maofan-bundle/conffiles
/etc/config/maofan
endef

define Package/luci-maofan-bundle/postinst
#!/bin/sh
[ -n "$$IPKG_INSTROOT" ] && exit 0
[ ! -f /etc/uci-defaults/30-luci-theme-maofan ] || /etc/uci-defaults/30-luci-theme-maofan
rm -f /tmp/luci-indexcache.*
/etc/init.d/rpcd reload >/dev/null 2>&1 || true
/etc/init.d/maofan-collector enable >/dev/null 2>&1 || true
/etc/init.d/maofan-collector restart >/dev/null 2>&1 || true
exit 0
endef

define Package/luci-maofan-bundle/prerm
#!/bin/sh
[ -n "$$IPKG_INSTROOT" ] && exit 0
/etc/init.d/maofan-collector stop >/dev/null 2>&1 || true
/etc/init.d/maofan-collector disable >/dev/null 2>&1 || true
rm -f /tmp/maofan-history.json /tmp/maofan-history.json.new
exit 0
endef

define Package/luci-maofan-bundle/postrm
#!/bin/sh
[ -n "$$IPKG_INSTROOT" ] && exit 0
[ "$$1" = upgrade ] && exit 0
uci -q delete luci.themes.Maofan
if [ "$$(uci -q get luci.main.mediaurlbase)" = /luci-static/maofan ]; then
	if [ -d /www/luci-static/bootstrap ]; then
		uci set luci.main.mediaurlbase=/luci-static/bootstrap
	elif [ -d /www/luci-static/argon ]; then
		uci set luci.main.mediaurlbase=/luci-static/argon
	fi
fi
uci commit luci
exit 0
endef

$(eval $(call BuildPackage,luci-maofan-bundle))
