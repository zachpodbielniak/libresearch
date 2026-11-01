/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-secret.h - credentials from config, files, the environment or env files */

#ifndef LRS_SECRET_H
#define LRS_SECRET_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib.h>
#include <yaml-glib.h>

G_BEGIN_DECLS

gchar *
lrs_expand_home(
	const gchar  *path
);

gboolean
lrs_env_file_lookup(
	const gchar  *path,
	const gchar  *name,
	gchar       **out_value,
	GError      **error
);

gboolean
lrs_secret_resolve(
	YamlMapping  *config,
	const gchar  *key,
	const gchar  *where,
	gchar       **out_secret,
	GError      **error
);

gboolean
lrs_secret_is_configured(
	YamlMapping  *config,
	const gchar  *key
);

G_END_DECLS

#endif /* LRS_SECRET_H */
