/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* ai-policy.h - keeping the assistant away from local files and commands */

#ifndef LRS_AI_POLICY_H
#define LRS_AI_POLICY_H

#include <libresearch.h>

G_BEGIN_DECLS

gboolean
lrs_ai_policy_apply(
	GObject      *provider,
	gboolean      allow_files,
	const gchar  *workdir,
	GError      **error
);

G_END_DECLS

#endif /* LRS_AI_POLICY_H */
