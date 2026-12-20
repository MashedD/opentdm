### OpenTDM Makefile ###
#
# Native Linux build:          make
# Windows cross build (MinGW): make CONFIG_FILE=.config-win64
#                              make CONFIG_FILE=.config-win32
# Without libcurl:             make USE_CURL=0
# Show full commands:          make V=1
#
# Archive with config/:        make release
# Oldest usable glibc:         make check-glibc
#
# Sources live in src/, objects go to build/ and the library to this directory.
# See ./build.sh for a wrapper that also builds libcurl for Windows.

ifdef CONFIG_FILE
    include $(CONFIG_FILE)
else
    -include .config
endif

# Toolchain prefix, such as x86_64-w64-mingw32- for cross builds.
CROSS ?=

ifeq ($(origin CC),default)
    CC := $(CROSS)gcc
endif
WINDRES ?= $(CROSS)windres
STRIP ?= $(CROSS)strip
OBJDUMP ?= $(CROSS)objdump
PKG_CONFIG ?= pkg-config
RM ?= rm -f

# Detect the target from the compiler, so cross builds get the right names.
MACHINE := $(shell $(CC) -dumpmachine)

ifneq ($(findstring mingw,$(MACHINE)),)
    CONFIG_WINDOWS ?= 1
endif

ifndef CPU
    ifdef CONFIG_32BIT
        CPU := x86
    else
        CPU := $(shell echo $(MACHINE) | cut -d- -f1 | sed -e s/i.86/x86/ -e s/amd64/x86_64/ -e s/arm64/aarch64/ -e s/arm.*/arm/)
    endif
endif

ifndef REV
    REV := $(shell git rev-list --count HEAD 2>/dev/null || echo 0)
endif

ifndef VER
    VER := r$(REV)~$(shell git rev-parse --short HEAD 2>/dev/null || echo unknown)
endif

CFLAGS ?= -O2 -g
CFLAGS += -std=gnu99 -fno-strict-aliasing -Wall -Wno-unused-but-set-variable
CPPFLAGS += -MMD -MP -DC_ONLY
CPPFLAGS += -DOPENTDM_VERSION='"$(VER)"' -DOPENTDM_REVISION=$(REV)
RCFLAGS += -DOPENTDM_VERSION='\"$(VER)\"' -DOPENTDM_REVISION=$(REV)
LDFLAGS += -shared
LIBS ?=

ifdef CONFIG_32BIT
    ifndef CONFIG_WINDOWS
        CFLAGS += -m32
        LDFLAGS += -m32
    endif
endif

# libcurl is used for downloading remote configs and sending match stats.
# Linux links against the system libcurl; Windows links a static libcurl,
# which ./build.sh builds and points PKG_CONFIG_PATH at.
USE_CURL ?= 1
ifeq ($(USE_CURL),1)
    ifdef CONFIG_WINDOWS
        CURL_PKG_FLAGS ?= --static
    endif
    CURL_CFLAGS ?= $(shell $(PKG_CONFIG) $(CURL_PKG_FLAGS) --cflags libcurl)
    CURL_LIBS ?= $(shell $(PKG_CONFIG) $(CURL_PKG_FLAGS) --libs libcurl)
    ifeq ($(strip $(CURL_LIBS)),)
        $(error libcurl not found by $(PKG_CONFIG); install it, set CURL_CFLAGS/CURL_LIBS, or build with USE_CURL=0)
    endif
    CPPFLAGS += -DHAVE_CURL $(CURL_CFLAGS)
    LIBS += $(CURL_LIBS)
endif

SRCDIR := src
SRCS := g_chase.c g_cmds.c g_combat.c g_func.c g_history.c g_items.c g_main.c \
    g_misc.c g_net.c g_phys.c g_save.c g_spawn.c g_svcmds.c g_target.c g_tdm_client.c \
    g_tdm_cmds.c g_tdm_core.c g_tdm_curl.c g_tdm_macros.c g_tdm_stats.c \
    g_tdm_vote.c g_tdm_votemenu.c g_trigger.c g_unlagged.c \
    g_utils.c g_weapon.c md5.c mt19937.c \
    p_client.c p_hud.c p_menu.c p_view.c p_weapon.c q_shared.c

ifdef CONFIG_WINDOWS
    SRCS += sys_win32.c
    RCSRCS := opentdm.rc
    CPPFLAGS += -DWIN32 -D_WIN32_WINNT=0x0601
    LDFLAGS += -static -static-libgcc -Wl,--nxcompat,--dynamicbase
    LIBS += -lws2_32
    TARGET ?= game$(CPU).dll
else
    SRCS += sys_linux.c
    RCSRCS :=
    CFLAGS += -fPIC -fvisibility=hidden
    LDFLAGS += -Wl,--no-undefined
    LIBS += -lm
    TARGET ?= game$(CPU).so
endif

BUILDDIR ?= build/$(basename $(TARGET))-$(MACHINE)
OBJS := $(SRCS:%.c=$(BUILDDIR)/%.o) $(RCSRCS:%.rc=$(BUILDDIR)/%.o)

# Define V=1 to show command lines.
ifdef V
    Q :=
    E := @true
else
    Q := @
    E := @echo
endif

.PHONY: all default clean strip test check-glibc release

default: all
all: $(TARGET)

-include $(OBJS:.o=.d)

$(BUILDDIR):
	$(Q)mkdir -p $@

$(BUILDDIR)/%.o: $(SRCDIR)/%.c | $(BUILDDIR)
	$(E) [CC] $<
	$(Q)$(CC) -c $(CPPFLAGS) $(CFLAGS) -o $@ $<

$(BUILDDIR)/%.o: $(SRCDIR)/%.rc | $(BUILDDIR)
	$(E) [RC] $<
	$(Q)$(WINDRES) $(RCFLAGS) -o $@ $<

$(TARGET): $(OBJS)
	$(E) [LD] $@
	$(Q)$(CC) $(LDFLAGS) -o $@ $^ $(LIBS)

# Checks of the shot clock and the snapshot history, without a server.
TESTS := $(BUILDDIR)/tests/history $(BUILDDIR)/tests/highping

$(BUILDDIR)/tests/%: tests/%.c $(BUILDDIR)/g_history.o
	$(Q)mkdir -p $(@D)
	$(E) [CC] $<
	$(Q)$(CC) $(filter-out -MMD -MP,$(CPPFLAGS)) -I$(SRCDIR) $(CFLAGS) -o $@ $^ -lm

test: $(TESTS)
	$(Q)set -e; for t in $(TESTS); do echo "[TEST] $$t"; $$t; done

clean:
	$(E) [CLEAN] $(TARGET)
	$(Q)$(RM) -r $(BUILDDIR) $(RELEASEDIR) $(TARGET)

strip: $(TARGET)
	$(E) [STRIP] $(TARGET)
	$(Q)$(STRIP) $(TARGET)

# A distributable archive: the built library plus every file in config/. Goes
# in release-<cpu>/, and "make clean" removes it with the
# rest. .tar.gz everywhere except the Windows cross-build, which gets .zip.
#
# The files are staged in a directory named after the release and packed from
# there, so the archive unpacks into one directory instead of over whatever
# the user happens to be standing in. OpenTDM reads its .cfg files from the
# game directory itself, not a config/ subdirectory, so everything sits side
# by side ready to be copied across.
#
# The library is NOT stripped. Run "make strip" first for a smaller archive.
RELEASEDIR ?= release-$(CPU)
RELEASENAME := opentdm-$(VER)-$(CPU)
RELEASESTAGE := $(RELEASEDIR)/$(RELEASENAME)
CONFIGS := $(wildcard config/*)

ifdef CONFIG_WINDOWS
    RELEASEARCHIVE := $(RELEASEDIR)/$(RELEASENAME).zip
else
    RELEASEARCHIVE := $(RELEASEDIR)/$(RELEASENAME).tar.gz
endif

release: $(RELEASEARCHIVE)

$(RELEASEARCHIVE): $(TARGET) $(CONFIGS)
	$(E) [STAGE] $(RELEASESTAGE)
	$(Q)$(RM) -r $(RELEASESTAGE)
	$(Q)mkdir -p $(RELEASESTAGE)
	$(Q)cp $(TARGET) $(RELEASESTAGE)/
	$(Q)cp $(CONFIGS) $(RELEASESTAGE)/
	$(E) [PACK] $@
	$(Q)$(RM) $@
ifdef CONFIG_WINDOWS
	$(Q)cd $(RELEASEDIR) && zip -q -r $(RELEASENAME).zip $(RELEASENAME)
else
	$(Q)tar -czf $@ -C $(RELEASEDIR) $(RELEASENAME)
endif
	$(Q)$(RM) -r $(RELEASESTAGE)

# Show the oldest glibc the library will load on, and the symbols that need
# it. A library only runs on the glibc it was built against or newer, so a
# build machine with a newer glibc can raise this without any code change.
check-glibc: $(TARGET)
	$(Q)v=$$($(OBJDUMP) -T $< | grep -o 'GLIBC_[0-9][0-9.]*' | sort -u -V | tail -n 1); \
	if [ -z "$$v" ]; then echo "$< doesn't link against glibc"; exit 0; fi; \
	echo "$< needs glibc $${v#GLIBC_} or newer, for:"; \
	$(OBJDUMP) -T $< | grep "($$v)" | awk '{print "    " $$NF}' | sort -u
