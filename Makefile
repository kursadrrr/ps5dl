PYTHON := python3
PS5_PAYLOAD_SDK ?= $(if $(wildcard ../sdk/ps5-payload-sdk),../sdk/ps5-payload-sdk,/opt/ps5-payload-sdk)
SDK := $(PS5_PAYLOAD_SDK)
TARGET := $(SDK)/target
LLVM_CONFIG ?= $(shell \
	for c in /opt/homebrew/opt/llvm@18/bin/llvm-config /usr/local/opt/llvm@18/bin/llvm-config llvm-config-18 llvm-config; do \
		p=$$(command -v "$$c" 2>/dev/null); \
		if [ -n "$$p" ]; then echo "$$p"; break; fi; \
	done)
HOST_CC ?= cc

PS5_CC := LLVM_CONFIG=$(LLVM_CONFIG) $(SDK)/bin/prospero-clang
PS5_STRIP := LLVM_CONFIG=$(LLVM_CONFIG) $(SDK)/bin/prospero-strip

SRCS := src/main.c src/notify.c src/json_util.c src/downloader.c src/http_server.c src/pkg_installer.c
HTML_HDR := include/assets_index_html.h
CA_HDR := include/assets_cacert_pem.h

PS5_CFLAGS := -DPS5_BUILD -O2 -Wall -Wextra -Wno-unused-parameter \
              -ffunction-sections -fdata-sections \
              -Iinclude -I$(TARGET)/include
PS5_LDFLAGS := -Wl,--gc-sections
PS5_LIBS := $(TARGET)/lib/libcurl.a \
            $(TARGET)/lib/libmbedtls.a \
            $(TARGET)/lib/libmbedx509.a \
            $(TARGET)/lib/libmbedcrypto.a \
            -L$(TARGET)/lib -lpthread -ldl -lSceNet

HOST_CFLAGS := -O2 -Wall -Wextra -Wno-unused-parameter -Iinclude
HOST_LIBS := -lcurl -lpthread

.PHONY: all ps5 host clean

all: ps5

$(HTML_HDR): web/index.html tools/gen_asset.py
	$(PYTHON) tools/gen_asset.py web/index.html $(HTML_HDR) assets_index_html

$(CA_HDR): $(TARGET)/etc/ca-bundle.crt tools/gen_asset.py
	$(PYTHON) tools/gen_asset.py $(TARGET)/etc/ca-bundle.crt $(CA_HDR) assets_cacert_pem

host: $(HTML_HDR) $(SRCS)
	$(HOST_CC) $(HOST_CFLAGS) -o ps5dl_host $(SRCS) $(HOST_LIBS)

ps5: $(HTML_HDR) $(CA_HDR) $(SRCS)
	$(PS5_CC) $(PS5_CFLAGS) $(PS5_LDFLAGS) -o ps5dl.elf $(SRCS) $(PS5_LIBS)
	$(PS5_STRIP) ps5dl.elf
	ls -lh ps5dl.elf

clean:
	rm -f ps5dl.elf ps5dl_host $(HTML_HDR) $(CA_HDR)
