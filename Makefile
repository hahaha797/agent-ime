CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2
VERSION := 0.1.10
ARCH := $(shell dpkg --print-architecture)
IBUS_MODULES := ibus-1.0 gio-2.0 rime gtk+-3.0
BUILD_DIR := build
ENGINE := $(BUILD_DIR)/agent-ime
PACKAGE_ROOT := $(BUILD_DIR)/package
PACKAGE := dist/agent-ime_$(VERSION)_$(ARCH).deb
ENGINE_DIR := /usr/lib/agent-ime
COMPONENT_DIR := /usr/share/ibus/component

.PHONY: all install deb test test-engine test-popup test-correction clean

all: $(ENGINE)

$(ENGINE): src/engine.c src/candidate-popup.c src/candidate-popup.h src/pinyin-corrector.c src/pinyin-corrector.h Makefile
	$(PKG_CONFIG) --print-errors --exists $(IBUS_MODULES)
	mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 -Wall -Wextra \
		$$($(PKG_CONFIG) --cflags $(IBUS_MODULES)) $(LDFLAGS) -o "$@" src/engine.c src/candidate-popup.c src/pinyin-corrector.c \
		$$($(PKG_CONFIG) --libs $(IBUS_MODULES)) $(LDLIBS)

install: $(ENGINE)
	install -Dm755 $(ENGINE) "$(DESTDIR)$(ENGINE_DIR)/agent-ime"
	install -Dm644 backend.py "$(DESTDIR)$(ENGINE_DIR)/backend.py"
	install -Dm644 prediction_history.py "$(DESTDIR)$(ENGINE_DIR)/prediction_history.py"
	install -Dm644 capture.py "$(DESTDIR)$(ENGINE_DIR)/capture.py"
	install -Dm755 packaging/agent-ime "$(DESTDIR)$(ENGINE_DIR)/cli"
	install -d "$(DESTDIR)/usr/bin"
	ln -sfnT ../lib/agent-ime/cli "$(DESTDIR)/usr/bin/agent-ime"
	install -Dm644 packaging/agent-ime.xml "$(DESTDIR)$(COMPONENT_DIR)/agent-ime.xml"
	install -Dm644 README.md "$(DESTDIR)/usr/share/doc/agent-ime/README.md"
	install -Dm644 README.en.md "$(DESTDIR)/usr/share/doc/agent-ime/README.en.md"
	install -Dm644 docs/candidates-correction.png "$(DESTDIR)/usr/share/doc/agent-ime/docs/candidates-correction.png"
	install -Dm644 LICENSE "$(DESTDIR)/usr/share/doc/agent-ime/LICENSE"
	install -Dm644 packaging/copyright "$(DESTDIR)/usr/share/doc/agent-ime/copyright"

deb: $(PACKAGE)

$(PACKAGE): $(ENGINE) backend.py prediction_history.py capture.py packaging/agent-ime packaging/agent-ime.xml packaging/control packaging/copyright README.md README.en.md docs/candidates-correction.png LICENSE Makefile
	rm -rf "$(PACKAGE_ROOT)"
	$(MAKE) install DESTDIR="$(abspath $(PACKAGE_ROOT))"
	mkdir -p "$(PACKAGE_ROOT)/DEBIAN" dist
	sed -e 's/@VERSION@/$(VERSION)/' -e 's/@ARCH@/$(ARCH)/' \
		packaging/control > "$(PACKAGE_ROOT)/DEBIAN/control"
	dpkg-deb --root-owner-group --build "$(PACKAGE_ROOT)" "$@"

test:
	PYTHONDONTWRITEBYTECODE=1 /usr/bin/python3 -m unittest -v test_backend test_capture

test-engine: $(ENGINE)
	PYTHONDONTWRITEBYTECODE=1 /usr/bin/python3 test_engine.py -v

$(BUILD_DIR)/test-pinyin-corrector: tests/test-pinyin-corrector.c src/pinyin-corrector.c src/pinyin-corrector.h
	mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 -Wall -Wextra -Isrc \
		$$($(PKG_CONFIG) --cflags glib-2.0 rime) $(LDFLAGS) -o "$@" \
		tests/test-pinyin-corrector.c src/pinyin-corrector.c \
		$$($(PKG_CONFIG) --libs glib-2.0 rime) $(LDLIBS)

test-correction: $(BUILD_DIR)/test-pinyin-corrector
	$(BUILD_DIR)/test-pinyin-corrector

$(BUILD_DIR)/test-candidate-position: tests/test-candidate-position.c src/candidate-popup.c src/candidate-popup.h
	mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 -Wall -Wextra -Isrc \
		$$($(PKG_CONFIG) --cflags gtk+-3.0 x11) $(LDFLAGS) -o "$@" \
		tests/test-candidate-position.c src/candidate-popup.c \
		$$($(PKG_CONFIG) --libs gtk+-3.0 x11) $(LDLIBS)

test-popup: $(BUILD_DIR)/test-candidate-position
	GDK_SCALE=1 xvfb-run -a -s '-screen 0 2000x1200x24' $(BUILD_DIR)/test-candidate-position
	GDK_SCALE=2 xvfb-run -a -s '-screen 0 2000x1200x24' $(BUILD_DIR)/test-candidate-position

clean:
	rm -rf "$(BUILD_DIR)" dist
