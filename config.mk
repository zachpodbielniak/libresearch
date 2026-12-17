# SPDX-License-Identifier: AGPL-3.0-or-later
#
# config.mk - feature, dependency and flag selection for libresearch.
#
# This file only decides *what* gets built and *how* it is compiled. The
# reusable recipes live in rules.mk and the target/source orchestration in
# the Makefile.

PROJECT_NAME  := libresearch
VERSION_MAJOR := 0
VERSION_MINOR := 11
VERSION_MICRO := 1
VERSION       := $(VERSION_MAJOR).$(VERSION_MINOR).$(VERSION_MICRO)
API_VERSION   := 1.0
LIB_NAME      := libresearch-$(API_VERSION)

GIT_SHA   := $(shell git rev-parse --short HEAD 2>/dev/null || echo unknown)

# ---------------------------------------------------------------------------
# Install layout
# ---------------------------------------------------------------------------

PREFIX        ?= /usr/local
BINDIR        ?= $(PREFIX)/bin
LIBDIR_SUFFIX := $(shell if [ -d /usr/lib64 ]; then echo lib64; else echo lib; fi)
LIBDIR        ?= $(PREFIX)/$(LIBDIR_SUFFIX)
INCLUDEDIR    ?= $(PREFIX)/include
DATADIR       ?= $(PREFIX)/share
SYSCONFDIR    ?= /etc
PKGCONFIGDIR  ?= $(LIBDIR)/pkgconfig
GIRDIR        ?= $(DATADIR)/gir-1.0
TYPELIBDIR    ?= $(LIBDIR)/girepository-1.0
MODULEDIR     ?= $(LIBDIR)/libresearch/modules
PKGDATADIR    ?= $(DATADIR)/libresearch

# ---------------------------------------------------------------------------
# Build type
# ---------------------------------------------------------------------------

DEBUG    ?= 0
SANITIZE ?= 0
GIR      ?= 0
V        ?= 0

ifeq ($(DEBUG),1)
    BUILD_TYPE := debug
else
    BUILD_TYPE := release
endif

ifeq ($(V),1)
    Q :=
else
    Q := @
endif

# Sanitized builds get their own tree: make does not notice a change of
# compiler flags, so sharing one would silently mix plain and
# instrumented objects (and a "sanitized" run would test neither).
OUTDIR := build/$(BUILD_TYPE)$(if $(filter 1,$(SANITIZE)),-sanitize)
OBJDIR := $(OUTDIR)/obj

CC           := gcc
AR           := ar
PKG_CONFIG   ?= pkg-config
GIR_SCANNER  ?= g-ir-scanner
GIR_COMPILER ?= g-ir-compiler
GLIB_COMPILE_RESOURCES ?= glib-compile-resources
INSTALL      := install
MKDIR_P      := mkdir -p

# ---------------------------------------------------------------------------
# System dependencies (pkg-config names)
#
# Fedora packages: gcc make pkgconf-pkg-config glib2-devel libsoup3-devel
# json-glib-devel libxml2-devel libyaml-devel gobject-introspection-devel
# ---------------------------------------------------------------------------

DEPS_LIB := glib-2.0 gobject-2.0 gio-2.0 gmodule-2.0 libsoup-3.0 \
            json-glib-1.0 libxml-2.0 yaml-0.1

# Probe each module on its own: a single failing combined query would
# silently drop the include flags of every module.
define check_dep
$(if $(shell $(PKG_CONFIG) --exists $(1) && echo yes),,$(error Missing pkg-config module '$(1)'; see docs/building.org for the Fedora package))
endef

SKIP_DEP_CHECK_GOALS := clean distclean install-skills uninstall-skills help \
                        list-packages
ifeq ($(filter-out $(SKIP_DEP_CHECK_GOALS),$(or $(MAKECMDGOALS),all)),)
else
    $(foreach dep,$(DEPS_LIB),$(call check_dep,$(dep)))
endif

CFLAGS_DEPS  := $(shell $(PKG_CONFIG) --cflags $(DEPS_LIB) 2>/dev/null)
LDFLAGS_DEPS := $(shell $(PKG_CONFIG) --libs $(DEPS_LIB) 2>/dev/null) -lm

# ---------------------------------------------------------------------------
# Vendored dependencies (git submodules under deps/, statically linked)
#
# Each is built by its own Makefile into build/<type>/ and exactly one copy
# of each archive is linked into our binaries.
# ---------------------------------------------------------------------------

DEPS_DIR      := $(CURDIR)/deps
YAML_GLIB_DIR := $(DEPS_DIR)/yaml-glib
HTMX_GLIB_DIR := $(DEPS_DIR)/htmx-glib
CRISPY_DIR    := $(DEPS_DIR)/crispy
LQL_DIR       := $(DEPS_DIR)/libre-query-language

YAML_GLIB_LIB := $(YAML_GLIB_DIR)/build/$(BUILD_TYPE)/libyaml-glib-1.0.a
HTMX_GLIB_LIB := $(HTMX_GLIB_DIR)/build/$(BUILD_TYPE)/libhtmx-glib-1.0.a
CRISPY_LIB    := $(CRISPY_DIR)/build/$(BUILD_TYPE)/libcrispy.a
# libre-query-language builds into build/<type>[-sanitize]/ like we do, and
# SANITIZE reaches its sub-make through MAKEFLAGS
LQL_OUT       := $(LQL_DIR)/build/$(BUILD_TYPE)$(if $(filter 1,$(SANITIZE)),-sanitize)
LQL_LIB       := $(LQL_OUT)/liblql-1.0.a

CFLAGS_YAML_GLIB := -I$(YAML_GLIB_DIR)/src
CFLAGS_HTMX_GLIB := -I$(HTMX_GLIB_DIR)/src -I$(HTMX_GLIB_DIR)/build/$(BUILD_TYPE)
CFLAGS_CRISPY    := -I$(CRISPY_DIR)/src -I$(CRISPY_DIR)/build/$(BUILD_TYPE)
CFLAGS_LQL       := -I$(LQL_DIR)/src -I$(LQL_OUT)/include
CFLAGS_LQL_CHART := -I$(LQL_DIR)/tools/common

# ---------------------------------------------------------------------------
# Optional AI modules (AI=1): ai (summaries, chat) and decide (relevance)
# through ai-glib. Off by default; nothing of ai-glib is built or linked
# without it.
#
# ai-glib registers GObject types, so a process must hold exactly ONE copy
# of it: two modules each linking the static archive would register the
# same type names twice and deadlock on the second. Its archive (with its
# mcp-glib) is therefore turned into one private shared library,
# libresearch-ai-glib.so, next to the modules' directory, which every AI
# module and test-ai link. Its bundled yaml-glib is not included: ours
# (newer) is the one copy, exported by the host.
# ---------------------------------------------------------------------------

AI ?= 0
AI_GLIB_DIR  := $(DEPS_DIR)/ai-glib
AI_GLIB_LIB  := $(AI_GLIB_DIR)/build/$(BUILD_TYPE)/libai-glib-1.0.a
MCP_GLIB_LIB := $(AI_GLIB_DIR)/deps/mcp-glib/build/libmcp-glib-1.0.a
AI_PKG_DEPS  := libdex-1 gstreamer-1.0 gstreamer-app-1.0 gio-unix-2.0

AI_SHARED_NAME := libresearch-ai-glib.so

ifeq ($(AI),1)
    CFLAGS_AI  := -I$(AI_GLIB_DIR)/src -I$(AI_GLIB_DIR)/build/$(BUILD_TYPE) \
                  -I$(AI_GLIB_DIR)/deps/mcp-glib/src \
                  $(shell $(PKG_CONFIG) --cflags $(AI_PKG_DEPS) 2>/dev/null)
    AI_PKG_LIBS := $(shell $(PKG_CONFIG) --libs $(AI_PKG_DEPS) 2>/dev/null)
    AI_LIBS    := $(AI_GLIB_LIB)
endif

# ---------------------------------------------------------------------------
# Optional personal index module (INDEX=1): a local full-text index of the
# pages libresearch reads, searchable as the engine "index" (SQLite FTS5).
# Off by default; nothing links SQLite without it.
#
# Fedora package: sqlite-devel
# ---------------------------------------------------------------------------

INDEX ?= 0
INDEX_PKG_DEPS := sqlite3

ifeq ($(INDEX),1)
    ifneq ($(filter-out $(SKIP_DEP_CHECK_GOALS),$(or $(MAKECMDGOALS),all)),)
        $(foreach dep,$(INDEX_PKG_DEPS),$(call check_dep,$(dep)))
    endif
    CFLAGS_INDEX   := $(shell $(PKG_CONFIG) --cflags $(INDEX_PKG_DEPS) 2>/dev/null)
    INDEX_PKG_LIBS := $(shell $(PKG_CONFIG) --libs $(INDEX_PKG_DEPS) 2>/dev/null)
endif

# ---------------------------------------------------------------------------
# Compiler flags
# ---------------------------------------------------------------------------

WARNINGS := -Wall -Wextra -Wshadow -Wformat=2 -Wpointer-arith \
            -Wmissing-prototypes -Wstrict-prototypes -Wdeclaration-after-statement \
            -Wundef -Wwrite-strings

CFLAGS_BASE := -std=gnu89 $(WARNINGS) -fPIC -MMD -MP \
               -DLRS_VERSION_STRING=\"$(VERSION)\" \
               -DLRS_GIT_SHA=\"$(GIT_SHA)\" \
               -DLRS_MODULEDIR=\"$(MODULEDIR)\" \
               -DLRS_PKGDATADIR=\"$(PKGDATADIR)\" \
               -DLRS_SYSCONFDIR=\"$(SYSCONFDIR)\" \
               -DLRS_INCLUDEDIR=\"$(INCLUDEDIR)\" \
               -DLRS_DEV_MODULE_DIR=\"$(CURDIR)/$(OUTDIR)/modules\" \
               -DLRS_DEV_DATA_DIR=\"$(CURDIR)/data\" \
               -DLRS_DEV_SRC_DIR=\"$(CURDIR)/src\"

ifeq ($(DEBUG),1)
    CFLAGS_BUILD := -g -O0
else
    CFLAGS_BUILD := -O2 -g
endif

ifeq ($(SANITIZE),1)
    CFLAGS_BUILD += -fsanitize=address,undefined -fno-omit-frame-pointer
    LDFLAGS_SAN  := -fsanitize=address,undefined
endif

CFLAGS_INC := -Isrc -I$(OUTDIR)/include $(CFLAGS_YAML_GLIB) $(CFLAGS_CRISPY) $(CFLAGS_LQL)

CFLAGS := $(CFLAGS_BASE) $(CFLAGS_BUILD) $(CFLAGS_INC) $(CFLAGS_DEPS)

# Include flags handed to the crispy compiler for script plugins, so a
# script sees exactly the headers a native module does. Baked into the
# binary: one source of truth for both plugin kinds.
CFLAGS_PLUGIN := -I$(CURDIR)/src -I$(CURDIR)/$(OUTDIR)/include $(CFLAGS_YAML_GLIB) $(CFLAGS_LQL) \
                 $(shell $(PKG_CONFIG) --cflags libsoup-3.0 json-glib-1.0 libxml-2.0 2>/dev/null)
CFLAGS += -DLRS_PLUGIN_CFLAGS="\"$(CFLAGS_PLUGIN)\""

# The host exports its symbols so crispy scripts and modules resolve the
# library API against the running executable.
LDFLAGS := $(LDFLAGS_SAN) -rdynamic

# ---------------------------------------------------------------------------
# Agent skill install locations (mirrors agent-skills/scripts/install.sh)
# ---------------------------------------------------------------------------

AGENTS_HOME ?= $(HOME)/.agents
CLAUDE_DIR  ?= $(HOME)/.claude
GROK_DIR    ?= $(HOME)/.grok
SKILLS_LINK ?= 0
