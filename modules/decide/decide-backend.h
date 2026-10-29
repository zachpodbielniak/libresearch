/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* decide-backend.h - building an ai-glib decision backend from settings */

#ifndef LRS_DECIDE_BACKEND_H
#define LRS_DECIDE_BACKEND_H

#include <libresearch.h>
#include <ai-glib.h>

G_BEGIN_DECLS

const gchar *
lrs_decide_backend_resolve(
	const gchar  *backend
);

GObject *
lrs_decide_backend_new(
	const gchar  *backend,
	const gchar  *model,
	const gchar  *base_url,
	const gchar  *api_key,
	guint         timeout_ms,
	AiConfig     *ai_config,
	gchar       **out_label,
	GError      **error
);

G_END_DECLS

#endif /* LRS_DECIDE_BACKEND_H */
