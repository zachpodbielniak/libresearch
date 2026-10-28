/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-script-loader.h - compiling crispy C script plugins */

#ifndef LRS_SCRIPT_LOADER_H
#define LRS_SCRIPT_LOADER_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

gchar *
lrs_script_loader_get_cflags(void);

gchar *
lrs_script_loader_compile(
	const gchar  *source_path,
	gboolean      force,
	GError      **error
);

gboolean
lrs_script_loader_run_config(
	gpointer      config,
	const gchar  *source_path,
	GError      **error
);

G_END_DECLS

#endif /* LRS_SCRIPT_LOADER_H */
