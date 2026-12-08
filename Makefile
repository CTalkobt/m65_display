# m65xdisplay — the m65display library, its CLI (m65d) and demos (m65xdisplay, m65display-gui).
#
#   make            library + m65d
#   make ethlets    reassemble the ethlets (needs ca45) into include/m65display/ethlets_gen.hpp
#   make test       host-side unit tests
#   make check-wayland  the Wayland compositor, scripted, with a GTK 3 test client (no MEGA65)
#   make clean

CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -g -Wall -Wextra
CPPFLAGS += -Iinclude
CA45     ?= ca45
PYTHON   ?= python3

BUILD    := build
LIB      := $(BUILD)/libm65display.a
LIB_SRC  := $(wildcard src/lib/*.cpp)
LIB_OBJ  := $(LIB_SRC:%.cpp=$(BUILD)/%.o)

ETHLETS  := ping read write call jump reset
ETHLET_SRC := $(wildcard ethlets/*.s45)
GEN      := include/m65display/ethlets_gen.hpp

.PHONY: all ethlets test check-wayland clean x gui

all: $(LIB) $(BUILD)/m65d x gui

# m65display-gui: memory browser and program runner (needs wxWidgets 3.x)
WX_CONFIG ?= wx-config
gui: $(BUILD)/m65display-gui
$(BUILD)/gui/m65display_gui.o: CXXFLAGS += $(shell $(WX_CONFIG) --cxxflags)
$(BUILD)/m65display-gui: $(BUILD)/gui/m65display_gui.o $(LIB)
	$(CXX) $(CXXFLAGS) $^ $(shell $(WX_CONFIG) --libs core,base) -o $@

# m65xdisplay: the MEGA65 as an X display or a Wayland compositor (needs the
# X11, wayland-server and xkbcommon development libraries, and wayland-scanner)
X_GEN    := x/xdisplay_gen.hpp
X_LIBS   := -lX11 -lXext -lXdamage -lXfixes -lXtst -lwayland-server -lxkbcommon
X_OBJ    := $(BUILD)/x/main.o $(BUILD)/x/display.o $(BUILD)/x/input.o $(BUILD)/x/wayland.o \
            $(BUILD)/gen/xdg-shell-protocol.o
XDG_XML  := $(shell pkg-config --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
x: $(BUILD)/m65xdisplay
$(BUILD)/m65xdisplay: $(X_OBJ) $(LIB)
	$(CXX) $(CXXFLAGS) $^ $(X_LIBS) -o $@
$(X_OBJ): $(X_GEN)
$(BUILD)/x/wayland.o: $(BUILD)/gen/xdg-shell-server-protocol.h
$(BUILD)/x/wayland.o: CPPFLAGS += -I$(BUILD)/gen
$(BUILD)/gen/xdg-shell-server-protocol.h: $(XDG_XML)
	@mkdir -p $(dir $@)
	wayland-scanner server-header $< $@
$(BUILD)/gen/xdg-shell-protocol.c: $(XDG_XML)
	@mkdir -p $(dir $@)
	wayland-scanner private-code $< $@
$(BUILD)/gen/xdg-shell-protocol.o: $(BUILD)/gen/xdg-shell-protocol.c
	$(CC) -c -O2 $< -o $@

# The generated header is kept in the tree, so a build without ca45 works;
# with ca45 on the PATH it is remade when an ethlet changes.
ifneq ($(shell command -v $(CA45) 2>/dev/null),)
$(GEN): $(ETHLET_SRC) tools/gen_ethlets.py
	$(PYTHON) tools/gen_ethlets.py $(CA45) ethlets $@ $(ETHLETS)
$(X_GEN): x/resident.s45 x/xdisplay.s45 $(ETHLET_SRC) tools/gen_ethlets.py
	$(PYTHON) tools/gen_ethlets.py --namespace m65display::xdisp --layout ethlets/layout.s45 $(CA45) x $@ xdisplay raw:resident
endif

ethlets:
	$(PYTHON) tools/gen_ethlets.py $(CA45) ethlets $(GEN) $(ETHLETS)
	$(PYTHON) tools/gen_ethlets.py --namespace m65display::xdisp --layout ethlets/layout.s45 $(CA45) x $(X_GEN) xdisplay raw:resident

$(BUILD)/%.o: %.cpp $(GEN)
	@mkdir -p $(dir $@)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@

$(LIB): $(LIB_OBJ)
	ar rcs $@ $^

$(BUILD)/m65d: $(BUILD)/cli/m65d.o $(LIB)
	$(CXX) $(CXXFLAGS) $^ -o $@

$(BUILD)/test_m65display: $(BUILD)/tests/test_m65display.o $(LIB)
	$(CXX) $(CXXFLAGS) $^ -o $@

test: $(BUILD)/test_m65display
	$(BUILD)/test_m65display

check-wayland: $(BUILD)/m65xdisplay
	$(PYTHON) tests/wayland/check.py $(BUILD)/m65xdisplay

clean:
	rm -rf $(BUILD)

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
