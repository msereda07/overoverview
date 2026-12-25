PKGS = wayland-client wayland-egl egl glesv2 pangocairo librsvg-2.0 gdk-pixbuf-2.0 libcjson xkbcommon
WP != pkg-config --variable=pkgdatadir wayland-protocols
XMLS = protocols/wlr-layer-shell-unstable-v1.xml protocols/umbriel-capture-scale-v1.xml \
	$(WP)/stable/xdg-shell/xdg-shell.xml $(WP)/stable/viewporter/viewporter.xml $(WP)/stable/tablet/tablet-v2.xml \
	$(WP)/stable/linux-dmabuf/linux-dmabuf-v1.xml $(WP)/staging/cursor-shape/cursor-shape-v1.xml \
	$(WP)/staging/ext-background-effect/ext-background-effect-v1.xml \
	$(WP)/staging/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml \
	$(WP)/staging/ext-image-capture-source/ext-image-capture-source-v1.xml \
	$(WP)/staging/ext-image-copy-capture/ext-image-copy-capture-v1.xml
OUT ?= build
CFLAGS ?= -O2 -g -Wall -Wextra

$(OUT)/overoverview: overoverview.c layout.h $(XMLS) Makefile
	mkdir -p $(OUT)
	for x in $(XMLS); do n=$$(basename $$x .xml); \
		wayland-scanner client-header $$x $(OUT)/$$n.h && wayland-scanner private-code $$x $(OUT)/$$n.c || exit 1; done
	$(CC) $(CFLAGS) -I$(OUT) -I. $$(pkg-config --cflags $(PKGS)) overoverview.c $(patsubst %.xml,$(OUT)/%.c,$(notdir $(XMLS))) \
		-o $@ $$(pkg-config --libs $(PKGS)) -lm

test: test_layout.c layout.h
	mkdir -p $(OUT)
	$(CC) -Wall -Wextra test_layout.c -o $(OUT)/test_layout -lm && $(OUT)/test_layout

.PHONY: test
