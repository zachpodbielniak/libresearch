# SPDX-License-Identifier: AGPL-3.0-or-later
#
# rules.mk - reusable compile, link, test and install recipes.

# ---------------------------------------------------------------------------
# Generated headers and resources
# ---------------------------------------------------------------------------

$(VERSION_H): src/lrs-version.h.in config.mk
	@$(MKDIR_P) $(dir $@)
	@echo "  GEN     $@"
	$(Q)sed -e 's|@VERSION_MAJOR@|$(VERSION_MAJOR)|g' \
	        -e 's|@VERSION_MINOR@|$(VERSION_MINOR)|g' \
	        -e 's|@VERSION_MICRO@|$(VERSION_MICRO)|g' \
	        -e 's|@VERSION@|$(VERSION)|g' \
	        -e 's|@API_VERSION@|$(API_VERSION)|g' $< > $@

# The commit hash is compiled into the binaries (LRS_GIT_SHA). The stamp is
# rewritten only when HEAD moves, so the files using it rebuild after a
# commit instead of keeping the hash of the build before it.
$(GIT_SHA_STAMP): FORCE
	@$(MKDIR_P) $(dir $@)
	$(Q)if [ "$$(cat $@ 2>/dev/null)" != "$(GIT_SHA)" ]; then echo "$(GIT_SHA)" > $@; fi

$(GIT_SHA_OBJS): $(GIT_SHA_STAMP)

.PHONY: FORCE
FORCE:

# The resource manifests are generated from the file lists so adding an
# engine definition or a theme is a matter of dropping a file into data/.
define gen_gresource
	@$(MKDIR_P) $(dir $@)
	@echo "  GEN     $@"
	$(Q){ echo '<?xml version="1.0" encoding="UTF-8"?>'; \
	     echo '<gresources><gresource prefix="$(1)">'; \
	     for f in $(2); do echo "<file alias=\"$${f#$(3)}\">$(CURDIR)/$$f</file>"; done; \
	     echo '</gresource></gresources>'; } > $@
endef

$(LIB_RES_XML): $(LIB_RES_FILES) Makefile
	$(call gen_gresource,/org/libresearch,$(LIB_RES_FILES),data/)

$(WEB_RES_XML): $(WEB_RES_FILES) Makefile
	$(call gen_gresource,/org/libresearch/web,$(WEB_RES_FILES),data/web/)

$(LIB_RES_C): $(LIB_RES_XML) $(LIB_RES_FILES)
	@echo "  GEN     $@"
	$(Q)$(GLIB_COMPILE_RESOURCES) --generate-source --c-name lrs_data --target=$@ $<

$(WEB_RES_C): $(WEB_RES_XML) $(WEB_RES_FILES)
	@echo "  GEN     $@"
	$(Q)$(GLIB_COMPILE_RESOURCES) --generate-source --c-name lrs_web_data --target=$@ $<

# Generated C cannot follow our prototype rules, so it gets the base
# warnings only; it is still compiled warning-free.
$(LIB_RES_OBJ): $(LIB_RES_C)
	@$(MKDIR_P) $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) -std=gnu89 -fPIC -Wall -O2 $(CFLAGS_DEPS) -c $< -o $@

$(WEB_RES_OBJ): $(WEB_RES_C)
	@$(MKDIR_P) $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) -std=gnu89 -fPIC -Wall -O2 $(CFLAGS_DEPS) -c $< -o $@

# ---------------------------------------------------------------------------
# Vendored dependencies
#
# The dependencies disagree on the archive target name: htmx-glib uses
# `static`, yaml-glib and crispy use `lib`. `make deps` forces a rebuild
# after a submodule bump; otherwise an archive is only built when missing.
# ---------------------------------------------------------------------------

.PHONY: dep-yaml-glib dep-htmx-glib dep-crispy dep-lql

dep-yaml-glib:
	$(Q)$(MAKE) --no-print-directory -C $(YAML_GLIB_DIR) DEBUG=$(DEBUG) lib
dep-htmx-glib:
	$(Q)$(MAKE) --no-print-directory -C $(HTMX_GLIB_DIR) DEBUG=$(DEBUG) static
dep-crispy:
	$(Q)$(MAKE) --no-print-directory -C $(CRISPY_DIR) DEBUG=$(DEBUG) lib
dep-ai-glib:
	$(Q)$(MAKE) --no-print-directory -C $(AI_GLIB_DIR) DEBUG=$(DEBUG) static
# only the library: it needs GLib alone, never LQL's own vendored deps
dep-lql:
	$(Q)$(MAKE) --no-print-directory -C $(LQL_DIR) DEBUG=$(DEBUG) lib

$(YAML_GLIB_LIB):
	@test -f $(YAML_GLIB_DIR)/Makefile || { echo "deps/yaml-glib missing: run 'git submodule update --init'"; exit 1; }
	$(Q)$(MAKE) --no-print-directory -C $(YAML_GLIB_DIR) DEBUG=$(DEBUG) lib
$(HTMX_GLIB_LIB):
	@test -f $(HTMX_GLIB_DIR)/Makefile || { echo "deps/htmx-glib missing: run 'git submodule update --init'"; exit 1; }
	$(Q)$(MAKE) --no-print-directory -C $(HTMX_GLIB_DIR) DEBUG=$(DEBUG) static
$(CRISPY_LIB):
	@test -f $(CRISPY_DIR)/Makefile || { echo "deps/crispy missing: run 'git submodule update --init'"; exit 1; }
	$(Q)$(MAKE) --no-print-directory -C $(CRISPY_DIR) DEBUG=$(DEBUG) lib
# liblql is rebuilt when its sources change (a submodule bump), so the
# headers libresearch compiles against always match the archive it links
LQL_SOURCES := $(wildcard $(LQL_DIR)/src/*.[ch] $(LQL_DIR)/src/*/*.[ch] $(LQL_DIR)/config.mk)
$(LQL_LIB): $(LQL_SOURCES)
	@test -f $(LQL_DIR)/Makefile || { echo "deps/libre-query-language missing: run 'git submodule update --init'"; exit 1; }
	$(Q)$(MAKE) --no-print-directory -C $(LQL_DIR) DEBUG=$(DEBUG) lib
$(AI_GLIB_LIB):
	@test -f $(AI_GLIB_DIR)/Makefile || { echo "deps/ai-glib missing: run 'git submodule update --init --recursive'"; exit 1; }
	$(Q)$(MAKE) --no-print-directory -C $(AI_GLIB_DIR) DEBUG=$(DEBUG) static

.PHONY: dep-ai-glib

# ---------------------------------------------------------------------------
# Objects
# ---------------------------------------------------------------------------

$(OBJDIR)/src/%.o: src/%.c $(VERSION_H) | $(YAML_GLIB_LIB) $(CRISPY_LIB) $(LQL_LIB)
	@$(MKDIR_P) $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CFLAGS) -DLRS_COMPILATION -c $< -o $@

$(OBJDIR)/clients/cli/%.o: clients/cli/%.c $(VERSION_H) | $(YAML_GLIB_LIB) $(LQL_LIB)
	@$(MKDIR_P) $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CFLAGS) -Iclients/cli -c $< -o $@

$(OBJDIR)/clients/web/%.o: clients/web/%.c $(VERSION_H) | $(HTMX_GLIB_LIB) $(YAML_GLIB_LIB) $(LQL_LIB)
	@$(MKDIR_P) $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CFLAGS) $(CFLAGS_HTMX_GLIB) $(CFLAGS_LQL_CHART) -Iclients/web -c $< -o $@

$(OBJDIR)/lql-chart/%.o: $(LQL_DIR)/tools/common/chart/%.c | $(LQL_LIB)
	@$(MKDIR_P) $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CFLAGS) $(CFLAGS_LQL_CHART) -c $< -o $@

$(OBJDIR)/tests/support/%.o: tests/support/%.c $(VERSION_H) | $(HTMX_GLIB_LIB) $(YAML_GLIB_LIB) $(LQL_LIB)
	@$(MKDIR_P) $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CFLAGS) $(CFLAGS_HTMX_GLIB) -Itests -DLRS_TEST_SRCDIR=\"$(CURDIR)/tests\" -c $< -o $@

# ---------------------------------------------------------------------------
# Library
# ---------------------------------------------------------------------------

$(STATIC_LIB): $(LIB_OBJS) $(LIB_RES_OBJ)
	@echo "  AR      $@"
	$(Q)rm -f $@
	$(Q)$(AR) rcs $@ $^

$(SHARED_LIB): $(LIB_OBJS) $(LIB_RES_OBJ) $(DEP_LIBS)
	@echo "  LD      $@"
	$(Q)$(CC) -shared -Wl,-soname,$(LIB_NAME).so.$(VERSION_MAJOR) -o $@ \
	    $(LIB_OBJS) $(LIB_RES_OBJ) \
	    -Wl,--whole-archive $(YAML_GLIB_LIB) $(LQL_LIB) -Wl,--no-whole-archive $(CRISPY_LIB) \
	    $(LDFLAGS_SAN) $(LDFLAGS_DEPS)
	$(Q)ln -sf $(LIB_NAME).so $(OUTDIR)/$(LIB_NAME).so.$(VERSION_MAJOR)

$(PC_FILE): libresearch.pc.in config.mk
	@echo "  GEN     $@"
	$(Q)sed -e 's|@PREFIX@|$(PREFIX)|g' -e 's|@LIBDIR@|$(LIBDIR)|g' \
	        -e 's|@INCLUDEDIR@|$(INCLUDEDIR)|g' -e 's|@VERSION@|$(VERSION)|g' \
	        -e 's|@API_VERSION@|$(API_VERSION)|g' -e 's|@DEPS@|$(DEPS_LIB)|g' $< > $@

# ---------------------------------------------------------------------------
# Executables
# ---------------------------------------------------------------------------

$(CLI_BIN): $(CLI_OBJS) $(LIB_OBJS) $(LIB_RES_OBJ) $(DEP_LIBS)
	@echo "  LD      $@"
	$(Q)$(CC) -o $@ $(CLI_OBJS) $(HOST_LINK) $(LDFLAGS) $(LDFLAGS_DEPS)

$(WEB_BIN): $(WEB_OBJS) $(WEB_RES_OBJ) $(LIB_OBJS) $(LIB_RES_OBJ) $(DEP_LIBS) $(HTMX_GLIB_LIB)
	@echo "  LD      $@"
	$(Q)$(CC) -o $@ $(WEB_OBJS) $(WEB_RES_OBJ) $(HTMX_GLIB_LIB) $(HOST_LINK) $(LDFLAGS) $(LDFLAGS_DEPS)

# ---------------------------------------------------------------------------
# Modules: modules/<name>/*.c -> $(OUTDIR)/modules/<name>.so
#
# Modules resolve the library API against the host executable, so they
# are linked without the library itself.
# ---------------------------------------------------------------------------

.SECONDEXPANSION:
$(OUTDIR)/modules/%.so: $$(wildcard modules/$$*/*.c) $(VERSION_H) | $(YAML_GLIB_LIB) $(LQL_LIB)
	@$(MKDIR_P) $(dir $@)
	@echo "  MODULE  $@"
	$(Q)$(CC) $(CFLAGS) -shared -o $@ $(filter %.c,$^) $(LDFLAGS_SAN)

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------

$(OUTDIR)/tests/modules/%.so: tests/modules/%.c $(VERSION_H) | $(YAML_GLIB_LIB) $(LQL_LIB)
	@$(MKDIR_P) $(dir $@)
	@echo "  MODULE  $@"
	$(Q)$(CC) $(CFLAGS) -shared -o $@ $< $(LDFLAGS_SAN)

$(OBJDIR)/tests/%.o: tests/%.c $(VERSION_H) | $(HTMX_GLIB_LIB) $(YAML_GLIB_LIB) $(LQL_LIB) $(AI_LIBS)
	@$(MKDIR_P) $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CFLAGS) $(CFLAGS_HTMX_GLIB) $(CFLAGS_AI) $(CFLAGS_INDEX) -Itests -Iclients/web -Iclients/cli \
	    -Imodules/ai -Imodules/decide -Imodules/index -Imodules/research \
	    -DLRS_TEST_SRCDIR=\"$(CURDIR)/tests\" \
	    -DLRS_TEST_BUILDDIR=\"$(CURDIR)/$(OUTDIR)\" -c $< -o $@

# Every test links the full host (library, web routes, CLI helpers) so it
# exercises exactly the code that ships, and exports symbols for the
# module-loading tests.
$(OUTDIR)/tests/test-%: $(OBJDIR)/tests/test-%.o $(TEST_SUPPORT_OBJS) $(WEB_LIB_OBJS) \
                        $(CLI_LIB_OBJS) $(WEB_RES_OBJ) $(LIB_OBJS) $(LIB_RES_OBJ) \
                        $(DEP_LIBS) $(HTMX_GLIB_LIB)
	@$(MKDIR_P) $(dir $@)
	@echo "  LD      $@"
	$(Q)$(CC) -o $@ $< $(TEST_SUPPORT_OBJS) $(WEB_LIB_OBJS) $(CLI_LIB_OBJS) \
	    $(WEB_RES_OBJ) $(HTMX_GLIB_LIB) $(HOST_LINK) $(LDFLAGS) $(LDFLAGS_DEPS)

# Modules linking ai-glib (AI=1): their objects use ai-glib's headers and
# are linked with ai-glib and mcp-glib into <name>.so. yaml-glib, the
# library and GLib resolve against the host, as for every module.
$(AI_MODULE_OBJS): $(OBJDIR)/%.o: %.c $(VERSION_H) | $(YAML_GLIB_LIB) $(LQL_LIB) $(AI_GLIB_LIB)
	@$(MKDIR_P) $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CFLAGS) $(CFLAGS_AI) -I$(dir $<) -Imodules/ai -c $< -o $@

# The one copy of ai-glib (see config.mk): its whole archive and its
# mcp-glib in a shared library; yaml-glib stays undefined, resolved from
# the host like every module's.
$(AI_SHARED): $(AI_GLIB_LIB)
	@echo "  SHLIB   $@"
	$(Q)$(CC) -shared -Wl,-soname,$(AI_SHARED_NAME) -o $@ \
	    -Wl,--whole-archive $(AI_GLIB_LIB) $(MCP_GLIB_LIB) -Wl,--no-whole-archive \
	    $(AI_PKG_LIBS) $(LDFLAGS_DEPS) $(LDFLAGS_SAN)

# AI modules find it one directory up from their own: build/<type>/ in
# the tree, $(LIBDIR)/libresearch/ once installed.
$(OUTDIR)/modules/ai.so: $(filter $(OBJDIR)/modules/ai/%,$(AI_MODULE_OBJS)) $(AI_SHARED)
	@$(MKDIR_P) $(dir $@)
	@echo "  MODULE  $@"
	$(Q)$(CC) -shared -o $@ $(filter %.o,$^) $(AI_SHARED) -Wl,-rpath,'$$ORIGIN/..' $(LDFLAGS_SAN)

$(OUTDIR)/modules/decide.so: $(filter $(OBJDIR)/modules/decide/%,$(AI_MODULE_OBJS)) $(AI_SHARED)
	@$(MKDIR_P) $(dir $@)
	@echo "  MODULE  $@"
	$(Q)$(CC) -shared -o $@ $(filter %.o,$^) $(AI_SHARED) -Wl,-rpath,'$$ORIGIN/..' $(LDFLAGS_SAN)

# research shares the ai module's provider setup, file policy and
# rendering (ai-setup, ai-policy, ai-render), compiled into it as well.
AI_SHARED_SRC_OBJS := $(OBJDIR)/modules/ai/ai-setup.o $(OBJDIR)/modules/ai/ai-policy.o $(OBJDIR)/modules/ai/ai-render.o

$(OUTDIR)/modules/research.so: $(filter $(OBJDIR)/modules/research/%,$(AI_MODULE_OBJS)) $(AI_SHARED_SRC_OBJS) $(AI_SHARED)
	@$(MKDIR_P) $(dir $@)
	@echo "  MODULE  $@"
	$(Q)$(CC) -shared -o $@ $(filter %.o,$^) $(AI_SHARED) -Wl,-rpath,'$$ORIGIN/..' $(LDFLAGS_SAN)

# test-ai links the modules' objects directly (minus their entry points),
# so it can test their internals as well as load the .so files like the
# daemon does.
$(OUTDIR)/tests/test-ai $(OUTDIR)/tests/test-research: $(OUTDIR)/tests/test-%: $(OBJDIR)/tests/test-%.o $(AI_MODULE_TEST_OBJS) $(TEST_SUPPORT_OBJS) $(WEB_LIB_OBJS) \
                        $(CLI_LIB_OBJS) $(WEB_RES_OBJ) $(LIB_OBJS) $(LIB_RES_OBJ) \
                        $(DEP_LIBS) $(HTMX_GLIB_LIB) $(AI_SHARED)
	@$(MKDIR_P) $(dir $@)
	@echo "  LD      $@"
	$(Q)$(CC) -o $@ $< $(AI_MODULE_TEST_OBJS) $(TEST_SUPPORT_OBJS) $(WEB_LIB_OBJS) $(CLI_LIB_OBJS) \
	    $(WEB_RES_OBJ) $(HTMX_GLIB_LIB) $(HOST_LINK) $(AI_SHARED) -Wl,-rpath,$(CURDIR)/$(OUTDIR) \
	    $(LDFLAGS) $(LDFLAGS_DEPS)

# The personal index module (INDEX=1): SQLite comes from the system;
# yaml-glib, the library and GLib resolve against the host.
$(INDEX_MODULE_OBJS): $(OBJDIR)/%.o: %.c $(VERSION_H) | $(YAML_GLIB_LIB) $(LQL_LIB)
	@$(MKDIR_P) $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CFLAGS) $(CFLAGS_INDEX) -I$(dir $<) -c $< -o $@

$(OUTDIR)/modules/index.so: $(INDEX_MODULE_OBJS)
	@$(MKDIR_P) $(dir $@)
	@echo "  MODULE  $@"
	$(Q)$(CC) -shared -o $@ $^ $(INDEX_PKG_LIBS) $(LDFLAGS_SAN)

# test-index links the module's objects (minus the entry point) to test
# the store directly, and loads index.so like the daemon does.
$(OUTDIR)/tests/test-index: $(OBJDIR)/tests/test-index.o $(INDEX_MODULE_TEST_OBJS) $(TEST_SUPPORT_OBJS) \
                           $(WEB_LIB_OBJS) $(CLI_LIB_OBJS) $(WEB_RES_OBJ) $(LIB_OBJS) $(LIB_RES_OBJ) \
                           $(DEP_LIBS) $(HTMX_GLIB_LIB)
	@$(MKDIR_P) $(dir $@)
	@echo "  LD      $@"
	$(Q)$(CC) -o $@ $< $(INDEX_MODULE_TEST_OBJS) $(TEST_SUPPORT_OBJS) $(WEB_LIB_OBJS) $(CLI_LIB_OBJS) \
	    $(WEB_RES_OBJ) $(HTMX_GLIB_LIB) $(HOST_LINK) $(INDEX_PKG_LIBS) $(LDFLAGS) $(LDFLAGS_DEPS)

# `make tests` builds and runs the hermetic suite. It depends on the
# modules, the test module and the CLI so the plugin and CLI tests can
# never pass by skipping a missing artifact.
tests: $(TEST_BINS) $(TEST_MODULE_SOS) $(MODULE_SOS) $(CLI_BIN) $(WEB_BIN)
	@pass=0; fail=0; failed=""; \
	for t in $(TEST_BINS); do \
		if LRS_TEST_LIVE=0 LSAN_OPTIONS=suppressions=$(CURDIR)/tests/lsan.supp $$t $(TEST_ARGS) > $$t.log 2>&1; then \
			pass=$$((pass + 1)); echo "  PASS    $$(basename $$t)"; \
		else \
			fail=$$((fail + 1)); failed="$$failed $$(basename $$t)"; \
			echo "  FAIL    $$(basename $$t) (log: $$t.log)"; \
		fi; \
	done; \
	echo ""; echo "  $$pass passed, $$fail failed"; \
	test $$fail -eq 0 || { echo "  failed:$$failed"; exit 1; }

test: tests

test-valgrind: $(TEST_BINS) $(TEST_MODULE_SOS) $(MODULE_SOS) $(CLI_BIN)
	@for t in $(TEST_BINS); do \
		echo "  VG      $$(basename $$t)"; \
		G_SLICE=always-malloc G_DEBUG=gc-friendly valgrind -q --error-exitcode=1 \
		    --leak-check=no $$t > /dev/null || exit 1; \
	done

# Live tests hit the real search engines. They are never part of `tests`.
test-live: $(OUTDIR)/tests/test-engines $(OUTDIR)/tests/test-lql $(CLI_BIN)
	$(Q)LRS_TEST_LIVE=1 $(OUTDIR)/tests/test-engines -p /engines/live
	$(Q)LRS_TEST_LIVE=1 $(OUTDIR)/tests/test-lql -p /lql/live/operators

# ---------------------------------------------------------------------------
# Generated configuration reference and default config
# ---------------------------------------------------------------------------

generate: $(CLI_BIN)
	$(Q)$(CLI_BIN) config defaults > data/default-config.yaml
	$(Q)$(CLI_BIN) config reference > docs/config-reference.org
	@echo "  GEN     data/default-config.yaml docs/config-reference.org"

# ---------------------------------------------------------------------------
# GObject introspection (opt-in: make GIR=1 gir)
# ---------------------------------------------------------------------------

GIR_FILE     := $(OUTDIR)/Libresearch-$(API_VERSION).gir
TYPELIB_FILE := $(OUTDIR)/Libresearch-$(API_VERSION).typelib
GIR_HDRS := $(filter-out src/lrs-private.h %-private.h,$(LIB_HDRS))
# the LQL types in libresearch's API (LqlEnvironment, LqlTable, ...) come
# from LQL's own GIR, built in its tree
LQL_GIR  := $(LQL_OUT)/Lql-1.0.gir

gir: $(TYPELIB_FILE)

$(LQL_GIR): $(LQL_LIB)
	$(Q)$(MAKE) --no-print-directory -C $(LQL_DIR) DEBUG=$(DEBUG) GIR=1 gir

$(GIR_FILE): $(SHARED_LIB) $(LIB_HDRS) $(LQL_GIR)
	@echo "  GIR     $@"
	$(Q)ln -sf $(LIB_NAME).so $(OUTDIR)/$(LIB_NAME).so.$(VERSION_MAJOR)
	$(Q)LD_LIBRARY_PATH=$(CURDIR)/$(OUTDIR) $(GIR_SCANNER) --quiet --warn-all --warn-error \
	    --namespace=Libresearch --nsversion=$(API_VERSION) \
	    --identifier-prefix=Lrs --symbol-prefix=lrs \
	    --library=research-$(API_VERSION) --library-path=$(OUTDIR) \
	    --include=GObject-2.0 --include=Gio-2.0 --include=Soup-3.0 --include=Json-1.0 \
	    --include-uninstalled=$(LQL_GIR) \
	    --pkg=glib-2.0 --pkg=gobject-2.0 --pkg=gio-2.0 --pkg=libsoup-3.0 --pkg=json-glib-1.0 \
	    --c-include=libresearch.h -DLRS_COMPILATION \
	    -Isrc -I$(OUTDIR)/include $(CFLAGS_YAML_GLIB) $(CFLAGS_CRISPY) $(CFLAGS_LQL) \
	    --output=$@ $(GIR_HDRS) $(LIB_SRCS)

$(TYPELIB_FILE): $(GIR_FILE)
	@echo "  TYPELIB $@"
	$(Q)$(GIR_COMPILER) --includedir=$(LQL_OUT) --output=$@ $<

# ---------------------------------------------------------------------------
# Install
# ---------------------------------------------------------------------------

install: all
	$(INSTALL) -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(LIBDIR) $(DESTDIR)$(PKGCONFIGDIR) \
	    $(DESTDIR)$(INCLUDEDIR)/$(LIB_NAME) $(DESTDIR)$(MODULEDIR) \
	    $(DESTDIR)$(PKGDATADIR) $(DESTDIR)$(DATADIR)/doc/libresearch
	$(INSTALL) -m 755 $(CLI_BIN) $(WEB_BIN) $(DESTDIR)$(BINDIR)/
	$(INSTALL) -m 644 $(STATIC_LIB) $(DESTDIR)$(LIBDIR)/
	$(INSTALL) -m 755 $(SHARED_LIB) $(DESTDIR)$(LIBDIR)/$(LIB_NAME).so.$(VERSION)
	ln -sf $(LIB_NAME).so.$(VERSION) $(DESTDIR)$(LIBDIR)/$(LIB_NAME).so.$(VERSION_MAJOR)
	ln -sf $(LIB_NAME).so.$(VERSION_MAJOR) $(DESTDIR)$(LIBDIR)/$(LIB_NAME).so
	$(INSTALL) -m 644 $(PC_FILE) $(DESTDIR)$(PKGCONFIGDIR)/
	cd src && for h in $(patsubst src/%,%,$(filter-out %-private.h,$(LIB_HDRS))); do \
		$(INSTALL) -D -m 644 $$h $(DESTDIR)$(INCLUDEDIR)/$(LIB_NAME)/$$h; done
	$(INSTALL) -m 644 $(VERSION_H) $(DESTDIR)$(INCLUDEDIR)/$(LIB_NAME)/
	for m in $(MODULE_SOS); do $(INSTALL) -m 755 $$m $(DESTDIR)$(MODULEDIR)/; done
	if [ -f $(AI_SHARED) ] && [ "$(AI)" = 1 ]; then \
		$(INSTALL) -m 755 $(AI_SHARED) $(DESTDIR)$(MODULEDIR)/../; fi
	$(INSTALL) -m 644 data/default-config.yaml $(DESTDIR)$(PKGDATADIR)/
	$(INSTALL) -m 644 docs/*.org $(DESTDIR)$(DATADIR)/doc/libresearch/
	@if [ -f $(TYPELIB_FILE) ]; then \
		$(INSTALL) -D -m 644 $(GIR_FILE) $(DESTDIR)$(GIRDIR)/$(notdir $(GIR_FILE)); \
		$(INSTALL) -D -m 644 $(TYPELIB_FILE) $(DESTDIR)$(TYPELIBDIR)/$(notdir $(TYPELIB_FILE)); \
	fi

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/libresearch $(DESTDIR)$(BINDIR)/libresearchd
	rm -f $(DESTDIR)$(LIBDIR)/$(LIB_NAME).a $(DESTDIR)$(LIBDIR)/$(LIB_NAME).so*
	rm -f $(DESTDIR)$(PKGCONFIGDIR)/$(LIB_NAME).pc
	rm -f $(DESTDIR)$(MODULEDIR)/../$(AI_SHARED_NAME)
	rm -rf $(DESTDIR)$(INCLUDEDIR)/$(LIB_NAME) $(DESTDIR)$(MODULEDIR) \
	    $(DESTDIR)$(PKGDATADIR) $(DESTDIR)$(DATADIR)/doc/libresearch
	rm -f $(DESTDIR)$(GIRDIR)/$(notdir $(GIR_FILE)) $(DESTDIR)$(TYPELIBDIR)/$(notdir $(TYPELIB_FILE))

# ---------------------------------------------------------------------------
# Agent skill
#
# Mirrors agent-skills/scripts/install.sh: the bundle is copied (or, with
# SKILLS_LINK=1, symlinked from this tree) into $(AGENTS_HOME)/skills and
# then symlinked from each agent's skills directory. A target that exists
# but is not this skill is left alone and reported.
# ---------------------------------------------------------------------------

SKILL_NAME := libresearch
SKILL_SRC  := $(CURDIR)/skills/$(SKILL_NAME)
SKILL_DST  := $(AGENTS_HOME)/skills/$(SKILL_NAME)
SKILL_LINKS := $(CLAUDE_DIR)/skills/$(SKILL_NAME) $(GROK_DIR)/skills/$(SKILL_NAME)

install-skills:
	@test -f "$(SKILL_SRC)/SKILL.md" || { echo "missing $(SKILL_SRC)/SKILL.md"; exit 1; }
	@$(MKDIR_P) "$(AGENTS_HOME)/skills"
	@dst="$(SKILL_DST)"; \
	if [ -L "$$dst" ]; then rm -f "$$dst" || exit 1; \
	elif [ -e "$$dst" ]; then \
		grep -qx "name: $(SKILL_NAME)" "$$dst/SKILL.md" 2>/dev/null || \
			{ echo "$$dst exists and is not the $(SKILL_NAME) skill; leaving it"; exit 1; }; \
		rm -rf "$$dst" || exit 1; \
	fi; \
	if [ "$(SKILLS_LINK)" = "1" ]; then ln -s "$(SKILL_SRC)" "$$dst" || exit 1; \
	else cp -R "$(SKILL_SRC)" "$$dst" && chmod -R u+rwX,go+rX "$$dst" || exit 1; fi; \
	echo "  INSTALL $$dst"
	@for link in $(SKILL_LINKS); do \
		$(MKDIR_P) "$$(dirname "$$link")"; \
		if [ -L "$$link" ]; then rm -f "$$link"; \
		elif [ -e "$$link" ]; then \
			grep -qx "name: $(SKILL_NAME)" "$$link/SKILL.md" 2>/dev/null || \
				{ echo "$$link exists and is not the $(SKILL_NAME) skill; leaving it"; exit 1; }; \
			rm -rf "$$link" || exit 1; \
		fi; \
		ln -s "$(SKILL_DST)" "$$link" && echo "  LINK    $$link -> $(SKILL_DST)" || exit 1; \
	done

uninstall-skills:
	@for p in $(SKILL_LINKS) $(SKILL_DST); do \
		if [ -L "$$p" ]; then rm -f "$$p" && echo "  REMOVE  $$p"; \
		elif [ -e "$$p" ] && grep -qx "name: $(SKILL_NAME)" "$$p/SKILL.md" 2>/dev/null; then \
			rm -rf "$$p" && echo "  REMOVE  $$p"; fi; \
	done

# ---------------------------------------------------------------------------
# Container
# ---------------------------------------------------------------------------

container:
	podman build -t localhost/libresearch:$(VERSION) -t localhost/libresearch:latest -f Containerfile .

# ---------------------------------------------------------------------------
# Housekeeping
# ---------------------------------------------------------------------------

clean:
	rm -rf build

distclean: clean
	-$(MAKE) -C $(YAML_GLIB_DIR) clean
	-$(MAKE) -C $(HTMX_GLIB_DIR) clean
	-$(MAKE) -C $(CRISPY_DIR) clean
	-test ! -f $(AI_GLIB_DIR)/Makefile || $(MAKE) -C $(AI_GLIB_DIR) clean
	-$(MAKE) -C $(LQL_DIR) clean

list-packages:
	@echo "Fedora build packages:"
	@echo "  gcc make pkgconf-pkg-config glib2-devel libsoup3-devel json-glib-devel"
	@echo "  libxml2-devel libyaml-devel gobject-introspection-devel"
	@echo "With AI=1 (ai-glib) also:"
	@echo "  libdex-devel gstreamer1-devel gstreamer1-plugins-base-devel"
	@echo "With INDEX=1 (personal index) also:"
	@echo "  sqlite-devel"

help:
	@echo "libresearch $(VERSION) targets:"
	@echo "  all              library, CLI, daemon and modules (default)"
	@echo "  lib cli server   individual pieces"
	@echo "  modules          built-in GModule modules"
	@echo "  deps             force a rebuild of the vendored submodules"
	@echo "  tests            build and run the hermetic test suite"
	@echo "  test-live        opt-in: test every engine against the live web"
	@echo "  test-valgrind    run the suite under valgrind"
	@echo "  gir              GObject introspection data (GIR=1)"
	@echo "  generate         regenerate default-config.yaml and the config reference"
	@echo "  install          install (PREFIX=$(PREFIX), DESTDIR supported)"
	@echo "  install-skills   install the /libresearch agent skill"
	@echo "  container        build the podman image"
	@echo "  list-packages    print the Fedora build packages"
	@echo "Flags: DEBUG=1 SANITIZE=1 V=1 SKILLS_LINK=1 AI=1 (AI summaries and chat via ai-glib)"
	@echo "       INDEX=1 (personal index of pages read, SQLite FTS5)"
