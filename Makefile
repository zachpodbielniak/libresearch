# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Makefile - target and source orchestration for libresearch.
#
#   make                 build the library, CLI, daemon and modules
#   make tests           build and run the hermetic GTest suite
#   make test-live       opt-in: run every engine against the live web
#   make install         install binaries, library, headers, data, modules
#   make install-skills  install the /libresearch agent skill
#   make help            list every target

include config.mk

.DEFAULT_GOAL := all

# ---------------------------------------------------------------------------
# Sources
# ---------------------------------------------------------------------------

LIB_SRCS := $(sort $(wildcard src/*.c src/*/*.c))
LIB_HDRS := $(sort $(wildcard src/*.h src/*/*.h))
LIB_OBJS := $(patsubst %.c,$(OBJDIR)/%.o,$(LIB_SRCS))

LIB_RES_XML := $(OUTDIR)/include/lrs-resources.gresource.xml
LIB_RES_C   := $(OUTDIR)/include/lrs-resources.c
LIB_RES_OBJ := $(OBJDIR)/lrs-resources.o
LIB_RES_FILES := $(sort $(wildcard data/engines/*.yaml data/schema/*.json)) data/bangs.yaml

WEB_RES_XML := $(OUTDIR)/include/lrs-web-resources.gresource.xml
WEB_RES_C   := $(OUTDIR)/include/lrs-web-resources.c
WEB_RES_OBJ := $(OBJDIR)/lrs-web-resources.o
WEB_RES_FILES := $(sort $(wildcard data/web/*.css data/web/*.js data/web/*.svg data/web/*.yaml data/web/themes/*.css))

VERSION_H := $(OUTDIR)/include/lrs-version.h
GIT_SHA_STAMP := $(OUTDIR)/git-sha.stamp
GIT_SHA_OBJS := $(OBJDIR)/clients/cli/main.o $(OBJDIR)/clients/web/main.o $(OBJDIR)/clients/web/web-static.o

CLI_SRCS := $(sort $(wildcard clients/cli/*.c))
CLI_OBJS := $(patsubst %.c,$(OBJDIR)/%.o,$(CLI_SRCS))
WEB_SRCS := $(sort $(wildcard clients/web/*.c))
WEB_OBJS := $(patsubst %.c,$(OBJDIR)/%.o,$(WEB_SRCS))
# LQL's chart model and SVG renderer (liblql-tools sources that need only
# liblql), compiled into the web client for charts on /query
LQL_CHART_SRCS := $(LQL_DIR)/tools/common/chart/lql-chart-model.c $(LQL_DIR)/tools/common/chart/lql-chart-svg.c
LQL_CHART_OBJS := $(patsubst $(LQL_DIR)/tools/common/chart/%.c,$(OBJDIR)/lql-chart/%.o,$(LQL_CHART_SRCS))
WEB_OBJS += $(LQL_CHART_OBJS)

# modules linking ai-glib (ai, decide) are built only with AI=1. Their
# objects are kept so test-ai can link them directly; each module's
# exported entry points live in its *-entry.c, left out of test-ai.
AI_MODULE_NAMES := ai decide research
MODULE_NAMES := $(notdir $(patsubst %/,%,$(sort $(dir $(wildcard modules/*/*.c)))))
ifneq ($(AI),1)
    MODULE_NAMES := $(filter-out $(AI_MODULE_NAMES),$(MODULE_NAMES))
endif
# the personal index (SQLite) is built only with INDEX=1; like the AI
# modules its objects are kept for test-index, minus the entry point
ifneq ($(INDEX),1)
    MODULE_NAMES := $(filter-out index,$(MODULE_NAMES))
endif
INDEX_MODULE_SRCS := $(sort $(wildcard modules/index/*.c))
INDEX_MODULE_OBJS := $(patsubst %.c,$(OBJDIR)/%.o,$(INDEX_MODULE_SRCS))
INDEX_MODULE_TEST_OBJS := $(filter-out %-entry.o,$(INDEX_MODULE_OBJS))
AI_MODULE_SRCS := $(sort $(foreach m,$(AI_MODULE_NAMES),$(wildcard modules/$(m)/*.c)))
AI_MODULE_OBJS := $(patsubst %.c,$(OBJDIR)/%.o,$(AI_MODULE_SRCS))
AI_MODULE_TEST_OBJS := $(filter-out %-entry.o,$(AI_MODULE_OBJS))
MODULE_SOS   := $(foreach m,$(MODULE_NAMES),$(OUTDIR)/modules/$(m).so)

TEST_SRCS := $(sort $(wildcard tests/test-*.c))
ifneq ($(AI),1)
    TEST_SRCS := $(filter-out tests/test-ai.c tests/test-research.c,$(TEST_SRCS))
endif
ifneq ($(INDEX),1)
    TEST_SRCS := $(filter-out tests/test-index.c,$(TEST_SRCS))
endif
TEST_BINS := $(patsubst tests/%.c,$(OUTDIR)/tests/%,$(TEST_SRCS))
TEST_SUPPORT_SRCS := $(sort $(wildcard tests/support/*.c))
TEST_SUPPORT_OBJS := $(patsubst %.c,$(OBJDIR)/%.o,$(TEST_SUPPORT_SRCS))
TEST_MODULE_SOS := $(patsubst tests/modules/%.c,$(OUTDIR)/tests/modules/%.so,$(sort $(wildcard tests/modules/*.c)))

# Web client objects other than main.c, shared with the web tests so the
# routes under test are the routes that ship.
WEB_LIB_OBJS := $(filter-out $(OBJDIR)/clients/web/main.o,$(WEB_OBJS))
CLI_LIB_OBJS := $(filter-out $(OBJDIR)/clients/cli/main.o,$(CLI_OBJS))

STATIC_LIB := $(OUTDIR)/$(LIB_NAME).a
SHARED_LIB := $(OUTDIR)/$(LIB_NAME).so
CLI_BIN    := $(OUTDIR)/libresearch
WEB_BIN    := $(OUTDIR)/libresearchd
AI_SHARED  := $(OUTDIR)/$(AI_SHARED_NAME)
PC_FILE    := $(OUTDIR)/$(LIB_NAME).pc

DEP_LIBS := $(YAML_GLIB_LIB) $(CRISPY_LIB) $(LQL_LIB)

# Every object in the library, in yaml-glib and in libre-query-language is
# linked into the executables so that modules and crispy scripts resolve
# any public symbol (and every GType) against the one copy in the host.
HOST_LINK := $(LIB_OBJS) $(LIB_RES_OBJ) \
             -Wl,--whole-archive $(YAML_GLIB_LIB) $(LQL_LIB) -Wl,--no-whole-archive \
             $(CRISPY_LIB)

.PHONY: all lib cli server modules deps gir tests test test-live test-valgrind \
        install uninstall install-skills uninstall-skills container clean \
        distclean help list-packages generate check-generated

all: lib cli server modules

lib: $(STATIC_LIB) $(SHARED_LIB) $(PC_FILE)
cli: $(CLI_BIN)
server: $(WEB_BIN)
modules: $(MODULE_SOS)
deps: dep-yaml-glib dep-htmx-glib dep-crispy dep-lql $(if $(filter 1,$(AI)),dep-ai-glib)

include rules.mk

# keep intermediate objects (test objects are built by pattern rules)
.SECONDARY:

-include $(LIB_OBJS:.o=.d) $(CLI_OBJS:.o=.d) $(WEB_OBJS:.o=.d) \
         $(TEST_SUPPORT_OBJS:.o=.d) \
         $(patsubst %,$(OBJDIR)/tests/%.d,$(basename $(notdir $(TEST_SRCS))))
