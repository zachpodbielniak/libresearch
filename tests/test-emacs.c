/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-emacs.c - the Emacs snippets of docs/research.org and docs/reader.org compile and work */

#include "support/lrs-test-support.h"

#include <glib/gstdio.h>
#include <string.h>

/*
 * docs/research.org carries an elisp block (#+name: libresearch-research-el)
 * that people copy into their own Emacs or cmacs configuration. This test
 * keeps the documentation honest:
 *
 *   1. the block is extracted from the org file exactly as published;
 *   2. batch Emacs byte-compiles it with warnings as errors;
 *   3. tests/emacs/libresearch-research-test.el (ERT) runs its commands
 *      against two fake `libresearch` programs written here: one printing
 *      an org answer (and progress on stderr), one failing with exit 5.
 *
 * docs/reader.org's block (#+name: libresearch-read-el) is checked the
 * same way with tests/emacs/libresearch-read-test.el.
 *
 * It needs no libresearch build, network or model, and is skipped when
 * `emacs` is not on PATH.
 */

#define BLOCK_END   "\n#+end_src"

/* The elisp block named @name in docs/@doc. */
static gchar *
extract_named_block(
	const gchar  *doc,
	const gchar  *name
){
	g_autofree gchar *path = g_build_filename(LRS_TEST_SRCDIR, "..", "docs", doc, NULL);
	g_autofree gchar *marker = g_strdup_printf("#+name: %s\n#+begin_src emacs-lisp\n", name);
	g_autofree gchar *text = NULL;
	const gchar *start;
	const gchar *end;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	start = strstr(text, marker);
	g_assert_nonnull(start);
	start += strlen(marker);
	end = strstr(start, BLOCK_END);
	g_assert_nonnull(end);
	return g_strndup(start, (gsize)(end - start + 1));
}

/* The documented research block. */
static gchar *
extract_block(void)
{
	return extract_named_block("research.org", "libresearch-research-el");
}

/* Writes an executable script @name in @dir; returns its path. */
static gchar *
write_script(
	const gchar  *dir,
	const gchar  *name,
	const gchar  *body
){
	gchar *path = g_build_filename(dir, name, NULL);

	g_assert_true(g_file_set_contents(path, body, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0755), ==, 0);
	return path;
}

/* Runs @argv with @envp; returns the exit status, failing loudly with
 * the output when it is not 0. */
static gint
run(
	gchar  **argv,
	gchar  **envp
){
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;
	g_autoptr(GError) error = NULL;
	gint status = -1;

	g_assert_true(g_spawn_sync(NULL, argv, envp, G_SPAWN_SEARCH_PATH, NULL, NULL, &out, &err, &status, &error));
	g_assert_no_error(error);
	if (!g_spawn_check_wait_status(status, NULL))
		g_test_message("%s failed:\n%s\n%s", argv[0], out, err);
	return g_spawn_check_wait_status(status, NULL) ? 0 : 1;
}

static void
test_snippet(void)
{
	g_autofree gchar *emacs = g_find_program_in_path("emacs");
	g_autofree gchar *dir = NULL;
	g_autofree gchar *el = NULL;
	g_autofree gchar *el_path = NULL;
	g_autofree gchar *fake = NULL;
	g_autofree gchar *fake_fail = NULL;
	g_autofree gchar *ert = g_build_filename(LRS_TEST_SRCDIR, "emacs", "libresearch-research-test.el", NULL);
	g_auto(GStrv) envp = NULL;

	if (emacs == NULL) {
		g_test_skip("emacs is not installed");
		return;
	}
	dir = g_build_filename(g_get_user_data_dir(), "emacs-snippet", NULL);
	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);

	/* 1. the block as published */
	el = extract_block();
	g_assert_nonnull(strstr(el, "lexical-binding: t"));
	el_path = g_build_filename(dir, "libresearch-research.el", NULL);
	g_assert_true(g_file_set_contents(el_path, el, -1, NULL));

	/* fakes: an org answer with progress on stderr, and a failure */
	fake = write_script(dir, "fake-libresearch",
		"#!/bin/sh\n"
		"for last; do :; done\n"
		"echo 'research: searching' >&2\n"
		"echo 'research: reading pages 1/1' >&2\n"
		"printf '#+title: %s\\n#+version: 1.0.0\\n\\n* Answer\\nAn answer [[https://a.example/][1]].\\n\\n"
		"* Sources\\n1. [[https://a.example/][A]]\\n' \"$last\"\n");
	fake_fail = write_script(dir, "fake-libresearch-fail",
		"#!/bin/sh\necho 'libresearch: the research module is not active' >&2\nexit 5\n");

	envp = g_get_environ();
	envp = g_environ_setenv(envp, "LRS_FAKE_LIBRESEARCH", fake, TRUE);
	envp = g_environ_setenv(envp, "LRS_FAKE_LIBRESEARCH_FAIL", fake_fail, TRUE);
	envp = g_environ_setenv(envp, "HOME", g_get_home_dir(), TRUE);

	/* 2. byte-compiles with warnings as errors */
	{
		gchar *argv[] = {
			emacs, (gchar *)"--batch", (gchar *)"-Q", (gchar *)"-L", dir,
			(gchar *)"--eval", (gchar *)"(setq byte-compile-error-on-warn t)",
			(gchar *)"-f", (gchar *)"batch-byte-compile", el_path, NULL
		};

		g_assert_cmpint(run(argv, envp), ==, 0);
	}

	/* 3. the ERT tests, against the compiled file */
	{
		gchar *argv[] = {
			emacs, (gchar *)"--batch", (gchar *)"-Q", (gchar *)"-L", dir,
			(gchar *)"-l", ert, (gchar *)"-f", (gchar *)"ert-run-tests-batch-and-exit", NULL
		};

		g_assert_cmpint(run(argv, envp), ==, 0);
	}
}

/* docs/reader.org's block: byte-compiles cleanly, and its commands write
 * and show what a fake `libresearch read -f org` prints. */
static void
test_reader_snippet(void)
{
	g_autofree gchar *emacs = g_find_program_in_path("emacs");
	g_autofree gchar *dir = NULL;
	g_autofree gchar *el = NULL;
	g_autofree gchar *el_path = NULL;
	g_autofree gchar *fake = NULL;
	g_autofree gchar *fake_fail = NULL;
	g_autofree gchar *ert = g_build_filename(LRS_TEST_SRCDIR, "emacs", "libresearch-read-test.el", NULL);
	g_auto(GStrv) envp = NULL;

	if (emacs == NULL) {
		g_test_skip("emacs is not installed");
		return;
	}
	dir = g_build_filename(g_get_user_data_dir(), "emacs-reader-snippet", NULL);
	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	el = extract_named_block("reader.org", "libresearch-read-el");
	g_assert_nonnull(strstr(el, "lexical-binding: t"));
	el_path = g_build_filename(dir, "libresearch-read.el", NULL);
	g_assert_true(g_file_set_contents(el_path, el, -1, NULL));

	/* the fake prints an org page; it echoes --server when given one */
	fake = write_script(dir, "fake-libresearch",
		"#!/bin/sh\n"
		"server=''\n"
		"if [ \"$1\" = --server ]; then server=\"$2\"; shift 2; fi\n"
		"for last; do :; done\n"
		"printf '#+title: Tallow page\\n#+source: %s\\n' \"$last\"\n"
		"if [ -n \"$server\" ]; then printf '#+server: %s\\n' \"$server\"; fi\n"
		"printf '\\n* Uses\\nSoap.\\n'\n");
	fake_fail = write_script(dir, "fake-libresearch-fail",
		"#!/bin/sh\necho 'libresearch: reader: no adapter reads it' >&2\nexit 1\n");
	envp = g_get_environ();
	envp = g_environ_setenv(envp, "LRS_FAKE_LIBRESEARCH", fake, TRUE);
	envp = g_environ_setenv(envp, "LRS_FAKE_LIBRESEARCH_FAIL", fake_fail, TRUE);
	envp = g_environ_setenv(envp, "HOME", g_get_home_dir(), TRUE);
	{
		gchar *argv[] = {
			emacs, (gchar *)"--batch", (gchar *)"-Q", (gchar *)"-L", dir,
			(gchar *)"--eval", (gchar *)"(setq byte-compile-error-on-warn t)",
			(gchar *)"-f", (gchar *)"batch-byte-compile", el_path, NULL
		};

		g_assert_cmpint(run(argv, envp), ==, 0);
	}
	{
		gchar *argv[] = {
			emacs, (gchar *)"--batch", (gchar *)"-Q", (gchar *)"-L", dir,
			(gchar *)"-l", ert, (gchar *)"-f", (gchar *)"ert-run-tests-batch-and-exit", NULL
		};

		g_assert_cmpint(run(argv, envp), ==, 0);
	}
}

int
main(
	int     argc,
	char  **argv
){
	lrs_test_init(&argc, &argv);
	g_test_add_func("/emacs/research-snippet", test_snippet);
	g_test_add_func("/emacs/reader-snippet", test_reader_snippet);
	return g_test_run();
}
