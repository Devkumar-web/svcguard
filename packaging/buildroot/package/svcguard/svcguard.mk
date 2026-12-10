################################################################################
#
# svcguard
#
################################################################################

SVCGUARD_VERSION = 1
SVCGUARD_SITE = $(BR2_EXTERNAL_SVCGUARD_PATH)/sources
SVCGUARD_SITE_METHOD = local
SVCGUARD_DEPENDENCIES = busybox
SVCGUARD_BOARD = $(BR2_EXTERNAL_SVCGUARD_PATH)/board/virt

define SVCGUARD_USERS
	svcguard 410 svcguard 410 * - - - Service supervisor
	sgvisitor 411 sgvisitor 411 * - - - Guest permission test
endef

define SVCGUARD_BUILD_CMDS
	cd $(@D) && $(TARGET_MAKE_ENV) CC="$(TARGET_CC)" ./build.sh
	cd $(@D)/kv && $(TARGET_MAKE_ENV) CXX="$(TARGET_CXX)" ./build.sh
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c17 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror \
		-I$(@D)/src $(@D)/bench/guest.c $(@D)/src/protocol/control.c \
		$(@D)/src/config/config.c -o $(@D)/build/sg-measure $(TARGET_LDFLAGS) -lm
endef

define SVCGUARD_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0644 $(SVCGUARD_BOARD)/seedrng $(TARGET_DIR)/etc/default/seedrng
	$(INSTALL) -D -m 0755 $(@D)/build/svcguardd $(TARGET_DIR)/usr/bin/svcguardd
	$(INSTALL) -D -m 0755 $(@D)/build/svcctl $(TARGET_DIR)/usr/bin/svcctl
	$(INSTALL) -D -m 0755 $(@D)/build/sensor-worker $(TARGET_DIR)/usr/libexec/svcguard/sensor-worker
	$(INSTALL) -D -m 0755 $(@D)/build/sg-measure $(TARGET_DIR)/usr/libexec/svcguard/sg-measure
	$(INSTALL) -D -m 0755 $(@D)/kv/build/server $(TARGET_DIR)/opt/redis-project/kv-server
	$(INSTALL) -D -m 0755 $(SVCGUARD_BOARD)/kv-run $(TARGET_DIR)/opt/redis-project/server
	$(INSTALL) -D -m 0644 $(SVCGUARD_SITE)/svcguard.conf $(TARGET_DIR)/etc/svcguard/svcguard.conf
	$(INSTALL) -D -m 0755 $(SVCGUARD_BOARD)/run $(TARGET_DIR)/etc/sv/svcguard/run
	touch $(TARGET_DIR)/etc/sv/svcguard/down
	ln -sfn /run/svcguard-supervise $(TARGET_DIR)/etc/sv/svcguard/supervise
	$(INSTALL) -D -m 0755 $(SVCGUARD_BOARD)/guest-test $(TARGET_DIR)/usr/libexec/svcguard/guest-test
	$(INSTALL) -D -m 0755 $(SVCGUARD_BOARD)/stubborn $(TARGET_DIR)/usr/libexec/svcguard/stubborn
	$(INSTALL) -D -m 0755 $(SVCGUARD_BOARD)/S99evaluation $(TARGET_DIR)/etc/init.d/S99evaluation
endef

define SVCGUARD_INSTALL_INIT_SYSV
	$(INSTALL) -D -m 0755 $(SVCGUARD_BOARD)/S60svcguard $(TARGET_DIR)/etc/init.d/S60svcguard
endef

$(eval $(generic-package))
