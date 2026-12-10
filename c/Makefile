CC ?= cc
BUILD_DIR ?= build
PKG_CONFIG ?= pkg-config
ILINK_PACKAGES := libcurl libcrypto json-c
BRIDGE_PACKAGES := sqlite3 libxml-2.0
ILINK_CFLAGS = $(shell $(PKG_CONFIG) --cflags $(ILINK_PACKAGES))
BRIDGE_CFLAGS = $(shell $(PKG_CONFIG) --cflags $(BRIDGE_PACKAGES))
LIB_LDLIBS = $(shell $(PKG_CONFIG) --libs $(BRIDGE_PACKAGES) $(ILINK_PACKAGES)) -letpan

CPPFLAGS += -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE $(ILINK_CFLAGS)
CFLAGS ?= -O2 -g -D_FORTIFY_SOURCE=3
CFLAGS += -std=c11 -Wall -Wextra -Wpedantic -Wformat=2 -Wshadow -Wstrict-prototypes -fstack-protector-strong -pthread
LDFLAGS += -pie -Wl,-z,relro,-z,now,-z,noexecstack
LDLIBS += $(LIB_LDLIBS) -pthread

BRIDGE_OBJECTS := $(addprefix $(BUILD_DIR)/,runtime.o store.o spool.o gmail.o pubsub.o mailbox.o mailbox_oauth.o)
ILINK_OBJECTS := $(addprefix $(BUILD_DIR)/,common.o wechat.o)
ILINK := $(BUILD_DIR)/libwechat-ilink.a
TARGET := $(BUILD_DIR)/wechat-dots-bridge

.PHONY: all ilink
all: $(TARGET)
ilink: $(ILINK)

$(TARGET): $(BRIDGE_OBJECTS) $(ILINK)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(ILINK): $(ILINK_OBJECTS)
	$(AR) rcs $@ $^

$(BRIDGE_OBJECTS): CPPFLAGS += $(BRIDGE_CFLAGS)
$(BRIDGE_OBJECTS): CFLAGS += -fPIE
$(ILINK_OBJECTS): CFLAGS += -fPIC

$(BUILD_DIR)/%.o: %.c | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(BUILD_DIR):
	mkdir -p $@

-include $(BRIDGE_OBJECTS:.o=.d) $(ILINK_OBJECTS:.o=.d)
