CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2
VERSION := 0.1.1
ARCH := $(shell dpkg --print-architecture)
IBUS_MODULES := ibus-1.0 gio-2.0 rime
BUILD_DIR := build
ENGINE := $(BUILD_DIR)/agent-ime
PACKAGE_ROOT := $(BUILD_DIR)/package
PACKAGE := dist/agent-ime_$(VERSION)_$(ARCH).deb
ENGINE_DIR := /usr/lib/agent-ime
COMPONENT_DIR := /usr/share/ibus/component

.PHONY: all install deb test clean

all: $(ENGINE)

$(ENGINE): src/engine.c Makefile
	$(PKG_CONFIG) --print-errors --exists $(IBUS_MODULES)
	mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 -Wall -Wextra \
		$$($(PKG_CONFIG) --cflags $(IBUS_MODULES)) $(LDFLAGS) -o "$@" "$<" \
		$$($(PKG_CONFIG) --libs $(IBUS_MODULES)) $(LDLIBS)

install: $(ENGINE)
	install -Dm755 $(ENGINE) "$(DESTDIR)$(ENGINE_DIR)/agent-ime"
	install -Dm644 backend.py "$(DESTDIR)$(ENGINE_DIR)/backend.py"
	install -Dm755 packaging/agent-ime "$(DESTDIR)/usr/bin/agent-ime"
	install -Dm644 packaging/agent-ime.xml "$(DESTDIR)$(COMPONENT_DIR)/agent-ime.xml"
	install -Dm644 README.md "$(DESTDIR)/usr/share/doc/agent-ime/README.md"
	install -Dm644 LICENSE "$(DESTDIR)/usr/share/doc/agent-ime/LICENSE"
	install -Dm644 packaging/copyright "$(DESTDIR)/usr/share/doc/agent-ime/copyright"

deb: $(PACKAGE)

$(PACKAGE): $(ENGINE) backend.py packaging/agent-ime packaging/agent-ime.xml packaging/control packaging/copyright README.md LICENSE Makefile
	rm -rf "$(PACKAGE_ROOT)"
	$(MAKE) install DESTDIR="$(abspath $(PACKAGE_ROOT))"
	mkdir -p "$(PACKAGE_ROOT)/DEBIAN" dist
	sed -e 's/@VERSION@/$(VERSION)/' -e 's/@ARCH@/$(ARCH)/' \
		packaging/control > "$(PACKAGE_ROOT)/DEBIAN/control"
	dpkg-deb --root-owner-group --build "$(PACKAGE_ROOT)" "$@"

test:
	PYTHONDONTWRITEBYTECODE=1 /usr/bin/python3 -m unittest -v test_backend

clean:
	rm -rf "$(BUILD_DIR)" dist
