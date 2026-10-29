/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-text.c - plain-text cleanup shared by parsers and renderers */

#include "core/lrs-text.h"

#include <errno.h>
#include <string.h>
#include <sys/random.h>

/**
 * lrs_text_normalize_space:
 * @text: (nullable): input text
 *
 * Collapses every run of Unicode whitespace (including no-break space) to
 * one ASCII space and trims both ends. Invalid UTF-8 is repaired first.
 *
 * Returns: (transfer full): the normalized text; "" for %NULL
 */
gchar *
lrs_text_normalize_space(
	const gchar  *text
){
	g_autofree gchar *valid = NULL;
	GString *out;
	const gchar *p;
	gboolean pending_space;

	if (text == NULL)
		return g_strdup("");

	valid = g_utf8_make_valid(text, -1);
	out = g_string_sized_new(strlen(valid));
	pending_space = FALSE;
	for (p = valid; *p != '\0'; p = g_utf8_next_char(p)) {
		gunichar c = g_utf8_get_char(p);

		if (g_unichar_isspace(c) || c == 0x00A0 || c == 0x200B) {
			pending_space = TRUE;
			continue;
		}
		if (pending_space && out->len > 0)
			g_string_append_c(out, ' ');
		pending_space = FALSE;
		g_string_append_unichar(out, c);
	}
	return g_string_free(out, FALSE);
}

/* Named entities common in search snippets; numeric ones are decoded
 * generically below. */
static const struct {
	const gchar *name;
	const gchar *text;
} named_entities[] = {
	{ "amp", "&" }, { "lt", "<" }, { "gt", ">" }, { "quot", "\"" },
	{ "apos", "'" }, { "nbsp", "\xc2\xa0" }, { "ndash", "\xe2\x80\x93" },
	{ "mdash", "\xe2\x80\x94" }, { "hellip", "\xe2\x80\xa6" },
	{ "lsquo", "\xe2\x80\x98" }, { "rsquo", "\xe2\x80\x99" },
	{ "ldquo", "\xe2\x80\x9c" }, { "rdquo", "\xe2\x80\x9d" },
	{ "middot", "\xc2\xb7" }, { "copy", "\xc2\xa9" }, { "reg", "\xc2\xae" },
	{ "trade", "\xe2\x84\xa2" }, { "deg", "\xc2\xb0" }, { "times", "\xc3\x97" },
	{ "laquo", "\xc2\xab" }, { "raquo", "\xc2\xbb" }, { "bull", "\xe2\x80\xa2" },
	{ NULL, NULL }
};

/**
 * lrs_text_decode_entities:
 * @text: (nullable): text containing HTML character references
 *
 * Decodes named (common subset) and numeric character references. Unknown
 * or malformed references are left as written. Code points that are not
 * valid Unicode scalar values decode to U+FFFD.
 *
 * Returns: (transfer full): the decoded text
 */
gchar *
lrs_text_decode_entities(
	const gchar  *text
){
	GString *out;
	const gchar *p;

	if (text == NULL)
		return g_strdup("");

	out = g_string_sized_new(strlen(text));
	p = text;
	while (*p != '\0') {
		const gchar *semi;
		gsize len;
		guint i;
		gboolean handled;

		if (*p != '&') {
			g_string_append_c(out, *p++);
			continue;
		}
		semi = strchr(p, ';');
		handled = FALSE;
		if (semi != NULL && (len = (gsize)(semi - p - 1)) > 0 && len < 12) {
			if (p[1] == '#') {
				gboolean hex = p[2] == 'x' || p[2] == 'X';
				const gchar *digits = p + (hex ? 3 : 2);
				gchar *end = NULL;
				guint64 cp;

				cp = g_ascii_strtoull(digits, &end, hex ? 16 : 10);
				if (end == semi && end > digits && g_ascii_isxdigit(*digits)) {
					if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
						cp = 0xFFFD;
					g_string_append_unichar(out, (gunichar)cp);
					handled = TRUE;
				}
			} else {
				for (i = 0; named_entities[i].name != NULL; i++) {
					if (strlen(named_entities[i].name) == len &&
					    strncmp(p + 1, named_entities[i].name, len) == 0) {
						g_string_append(out, named_entities[i].text);
						handled = TRUE;
						break;
					}
				}
			}
		}
		if (handled) {
			p = semi + 1;
		} else {
			g_string_append_c(out, *p++);
		}
	}
	return g_string_free(out, FALSE);
}

/**
 * lrs_text_strip_html:
 * @text: (nullable): text that may contain markup
 *
 * Removes tags (and the contents of script and style elements), decodes
 * character references and normalizes whitespace. This produces display
 * text; it is not a sanitizer, so output is still escaped when rendered.
 *
 * Returns: (transfer full): plain text
 */
gchar *
lrs_text_strip_html(
	const gchar  *text
){
	g_autoptr(GString) out = NULL;
	g_autofree gchar *decoded = NULL;
	const gchar *p;

	if (text == NULL)
		return g_strdup("");

	out = g_string_sized_new(strlen(text));
	p = text;
	while (*p != '\0') {
		if (*p == '<' && (g_ascii_isalpha(p[1]) || p[1] == '/' || p[1] == '!')) {
			const gchar *close;

			/* drop script/style bodies entirely */
			if (g_ascii_strncasecmp(p, "<script", 7) == 0 ||
			    g_ascii_strncasecmp(p, "<style", 6) == 0) {
				const gchar *tag = (p[1] == 's' || p[1] == 'S') && (p[2] == 'c' || p[2] == 'C') ?
					"</script" : "</style";
				const gchar *q = p;

				close = NULL;
				while ((q = strchr(q + 1, '<')) != NULL) {
					if (g_ascii_strncasecmp(q, tag, strlen(tag)) == 0) {
						close = strchr(q, '>');
						break;
					}
				}
				if (close == NULL)
					break;
				p = close + 1;
				continue;
			}
			close = strchr(p, '>');
			if (close == NULL)
				break;
			/* block-level boundaries become spaces so words do not merge */
			g_string_append_c(out, ' ');
			p = close + 1;
			continue;
		}
		g_string_append_c(out, *p++);
	}
	decoded = lrs_text_decode_entities(out->str);
	return lrs_text_normalize_space(decoded);
}

/**
 * lrs_text_truncate:
 * @text: (nullable): text
 * @max_chars: maximum length in characters, including the ellipsis
 *
 * Shortens @text at a word boundary where possible and appends "…".
 *
 * Returns: (transfer full): the possibly shortened text
 */
gchar *
lrs_text_truncate(
	const gchar  *text,
	glong         max_chars
){
	const gchar *cut;
	const gchar *space;
	GString *out;

	if (text == NULL)
		return g_strdup("");
	if (max_chars < 2 || g_utf8_strlen(text, -1) <= max_chars)
		return g_strdup(text);

	cut = g_utf8_offset_to_pointer(text, max_chars - 1);
	space = cut;
	while (space > text && *space != ' ')
		space--;
	if (space > text + (cut - text) / 2)
		cut = space;
	out = g_string_new_len(text, (gssize)(cut - text));
	while (out->len > 0 && (out->str[out->len - 1] == ' ' ||
	                        out->str[out->len - 1] == ',' ||
	                        out->str[out->len - 1] == '.'))
		g_string_truncate(out, out->len - 1);
	g_string_append(out, "\xe2\x80\xa6");
	return g_string_free(out, FALSE);
}

/**
 * lrs_text_escape_html:
 * @text: (nullable): untrusted text
 *
 * Escapes &, <, >, " and ' so the result is safe in HTML text and in
 * double- or single-quoted attribute values. It is not sufficient for
 * URL, script or style contexts; URLs are validated separately.
 *
 * Returns: (transfer full): the escaped text
 */
gchar *
lrs_text_escape_html(
	const gchar  *text
){
	return g_markup_escape_text(text != NULL ? text : "", -1);
}

/**
 * lrs_random_token:
 * @n_bytes: how many random bytes, 1 to 64 (16 gives 128 bits)
 *
 * A secret for URLs, cookies and forms: @n_bytes from the kernel's
 * cryptographic generator (getrandom(2)), as lowercase hex. GLib's
 * g_random_*() is a Mersenne Twister and must not be used for secrets.
 * Aborts if the kernel cannot supply randomness, rather than return a
 * guessable token.
 *
 * Returns: (transfer full): 2 * @n_bytes hex digits
 */
gchar *
lrs_random_token(
	guint  n_bytes
){
	guint8 bytes[64];
	GString *out;
	gsize filled = 0;
	guint i;

	g_return_val_if_fail(n_bytes >= 1 && n_bytes <= sizeof bytes, NULL);

	/* getrandom may return short reads or be interrupted by a signal */
	while (filled < n_bytes) {
		gssize got = getrandom(bytes + filled, n_bytes - filled, 0);

		if (got < 0) {
			if (errno == EINTR)
				continue;
			g_error("libresearch: getrandom failed: %s", g_strerror(errno));
		}
		filled += (gsize)got;
	}
	out = g_string_sized_new(n_bytes * 2);
	for (i = 0; i < n_bytes; i++)
		g_string_append_printf(out, "%02x", bytes[i]);
	return g_string_free(out, FALSE);
}
