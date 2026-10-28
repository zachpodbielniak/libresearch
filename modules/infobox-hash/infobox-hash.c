/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* infobox-hash.c - module: hashes, base64 and UUIDs as instant answers */

#include <libresearch.h>
#include <string.h>

/*
 * A complete example of a native module: an LrsModule subclass that also
 * implements LrsInfoboxProvider. It answers
 *
 *   md5 TEXT | sha1 TEXT | sha256 TEXT | sha512 TEXT
 *   base64 TEXT | base64d TEXT
 *   uuid
 *
 * Configuration (modules.infobox-hash):
 *   enabled: true|false
 *   uppercase: true|false   print hex digests in upper case
 *
 * The same source also works as a crispy script plugin: copy it into
 * ~/.config/libresearch/plugins/ (and rename the module).
 */

#define HASH_TYPE_MODULE (hash_module_get_type())
G_DECLARE_FINAL_TYPE(HashModule, hash_module, HASH, MODULE, LrsModule)

struct _HashModule
{
	LrsModule  parent_instance;
	gboolean   uppercase;
};

static void hash_infobox_init(LrsInfoboxProviderInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(HashModule, hash_module, LRS_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(LRS_TYPE_INFOBOX_PROVIDER, hash_infobox_init))

static const struct {
	const gchar    *word;
	GChecksumType   type;
} algorithms[] = {
	{ "md5 ", G_CHECKSUM_MD5 },
	{ "sha1 ", G_CHECKSUM_SHA1 },
	{ "sha256 ", G_CHECKSUM_SHA256 },
	{ "sha512 ", G_CHECKSUM_SHA512 },
};

static const gchar *
get_id(
	LrsInfoboxProvider  *provider
){
	(void)provider;
	return "hash";
}

static gboolean
matches(
	LrsInfoboxProvider  *provider,
	LrsQuery            *query
){
	const gchar *text = query->text;
	guint i;

	(void)provider;
	if (g_ascii_strcasecmp(text, "uuid") == 0 || g_ascii_strcasecmp(text, "guid") == 0)
		return TRUE;
	if (g_ascii_strncasecmp(text, "base64 ", 7) == 0 || g_ascii_strncasecmp(text, "base64d ", 8) == 0)
		return TRUE;
	for (i = 0; i < G_N_ELEMENTS(algorithms); i++) {
		if (g_ascii_strncasecmp(text, algorithms[i].word, strlen(algorithms[i].word)) == 0)
			return TRUE;
	}
	return FALSE;
}

static LrsInfobox *
compute(
	LrsInfoboxProvider  *provider,
	LrsQuery            *query,
	GError             **error
){
	HashModule *self = HASH_MODULE(provider);
	const gchar *text = query->text;
	LrsInfobox *box;
	guint i;

	(void)error;
	if (g_ascii_strcasecmp(text, "uuid") == 0 || g_ascii_strcasecmp(text, "guid") == 0) {
		g_autofree gchar *uuid = g_uuid_string_random();

		box = lrs_infobox_new("hash", uuid);
		box->subtitle = g_strdup("Random UUID (v4)");
		return box;
	}
	if (g_ascii_strncasecmp(text, "base64d ", 8) == 0) {
		gsize len = 0;
		g_autofree guchar *decoded = g_base64_decode(text + 8, &len);
		g_autofree gchar *shown = NULL;

		if (decoded == NULL || len == 0 || !g_utf8_validate((const gchar *)decoded, (gssize)len, NULL))
			return NULL;
		shown = g_strndup((const gchar *)decoded, len);
		box = lrs_infobox_new("hash", shown);
		box->subtitle = g_strdup("base64 decoded");
		return box;
	}
	if (g_ascii_strncasecmp(text, "base64 ", 7) == 0) {
		g_autofree gchar *encoded = g_base64_encode((const guchar *)text + 7, strlen(text + 7));

		box = lrs_infobox_new("hash", encoded);
		box->subtitle = g_strdup("base64 encoded");
		return box;
	}
	for (i = 0; i < G_N_ELEMENTS(algorithms); i++) {
		gsize wlen = strlen(algorithms[i].word);

		if (g_ascii_strncasecmp(text, algorithms[i].word, wlen) == 0) {
			g_autofree gchar *digest = g_compute_checksum_for_string(algorithms[i].type, text + wlen, -1);
			g_autofree gchar *label = g_ascii_strup(algorithms[i].word, (gssize)wlen - 1);

			if (self->uppercase) {
				gchar *upper = g_ascii_strup(digest, -1);

				g_free(digest);
				digest = upper;
			}
			box = lrs_infobox_new("hash", digest);
			box->subtitle = g_strdup_printf("%s of \"%s\"", label, text + wlen);
			return box;
		}
	}
	return NULL;
}

static void
hash_infobox_init(LrsInfoboxProviderInterface *iface)
{
	iface->get_id = get_id;
	iface->matches = matches;
	iface->compute = compute;
}

static gboolean
hash_module_configure(
	LrsModule    *module,
	YamlMapping  *config,
	GError      **error
){
	HashModule *self = HASH_MODULE(module);
	const gchar *upper;

	if (config == NULL)
		return TRUE;
	upper = yaml_mapping_get_string_member(config, "uppercase");
	if (upper != NULL && g_ascii_strcasecmp(upper, "true") != 0 && g_ascii_strcasecmp(upper, "false") != 0) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_CONFIG,
		                    "modules.infobox-hash.uppercase must be true or false");
		return FALSE;
	}
	self->uppercase = upper != NULL && g_ascii_strcasecmp(upper, "true") == 0;
	return TRUE;
}

static void
hash_module_class_init(HashModuleClass *klass)
{
	LRS_MODULE_CLASS(klass)->configure = hash_module_configure;
}

static void
hash_module_init(HashModule *self)
{
	lrs_module_set_info(LRS_MODULE(self), "infobox-hash",
	                    "Hashes (md5/sha1/sha256/sha512), base64 and UUIDs as instant answers",
	                    LRS_VERSION);
}

LRS_MODULE_DEFINE_ENTRY(HASH_TYPE_MODULE)
