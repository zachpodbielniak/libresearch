/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* decide-module.h - the decision module type */

#ifndef LRS_DECIDE_MODULE_H
#define LRS_DECIDE_MODULE_H

#include <libresearch.h>

G_BEGIN_DECLS

#define LRS_DECIDE_TYPE_MODULE (lrs_decide_module_get_type())
G_DECLARE_FINAL_TYPE(LrsDecideModule, lrs_decide_module, LRS_DECIDE, MODULE, LrsModule)

/**
 * lrs_decide_failure_warning:
 * @label: the model's display label, e.g. "typesafe / jev-latest"
 * @error: why the relevance decision failed
 *
 * The one-line warning a search shows when the relevance filter could
 * not run, naming the cause in plain words (out of credits, a rejected
 * key, rate limited, timed out) or else the provider's own message.
 *
 * Returns: (transfer full): "relevance filter off: LABEL REASON; results
 *   are not filtered"
 */
gchar *
lrs_decide_failure_warning(
	const gchar   *label,
	const GError  *error
);

G_END_DECLS

#endif /* LRS_DECIDE_MODULE_H */
