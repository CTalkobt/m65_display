# m65xdisplay — the innards library, its CLI (m65i) and demos (m65xdisplay, innards-gui).
#
#   make            library + m65i
#   make ethlets    reassemble the ethlets (needs ca45) into include/innards/ethlets_gen.hpp
#   make test       host-side unit tests
#   make clean

CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -g -Wall -Wextra
CPPFLAGS += -Iinclude
CA45     ?= ca45
PYTHON   ?= python3

BUILD    := build
LIB      := $(BUILD)/libinnards.a
LIB_SRC  := $(wildcard src/lib/*.cpp)
LIB_OBJ  := $(LIB_SRC:%.cpp=$(BUILD)/%.o)

ETHLETS  := ping read write call jump reset
ETHLET_SRC := $(wildcard ethlets/*.s45)
GEN      := include/innards/ethlets_gen.hpp

.PHONY: all ethlets test clean x gui

all: $(LIB) $(BUILD)/m65i x gui

# innards-gui: memory browser and program runner (needs wxWidgets 3.x)
WX_CONFIG ?= wx-config
gui: $(BUILD)/innards-gui
$(BUILD)/gui/innards_gui.o: CXXFLAGS += $(shell $(WX_CONFIG) --cxxflags)
$(BUILD)/innards-gui: $(BUILD)/gui/innards_gui.o $(LIB)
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
	$(PYTHON) tools/gen_ethlets.py --namespace innards::xdisp --layout ethlets/layout.s45 $(CA45) x $@ xdisplay raw:resident
endif

ethlets:
	$(PYTHON) tools/gen_ethlets.py $(CA45) ethlets $(GEN) $(ETHLETS)
	$(PYTHON) tools/gen_ethlets.py --namespace innards::xdisp --layout ethlets/layout.s45 $(CA45) x $(X_GEN) xdisplay raw:resident

$(BUILD)/%.o: %.cpp $(GEN)
	@mkdir -p $(dir $@)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@

$(LIB): $(LIB_OBJ)
	ar rcs $@ $^

$(BUILD)/m65i: $(BUILD)/cli/m65i.o $(LIB)
	$(CXX) $(CXXFLAGS) $^ -o $@

$(BUILD)/test_innards: $(BUILD)/tests/test_innards.o $(LIB)
	$(CXX) $(CXXFLAGS) $^ -o $@

test: $(BUILD)/test_innards
	$(BUILD)/test_innards

clean:
	rm -rf $(BUILD)

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
