/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-ranker.h - merging and ranking results from several engines */

#ifndef LRS_RANKER_H
#define LRS_RANKER_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib.h>
#include "lrs-types.h"

G_BEGIN_DECLS

GPtrArray *
lrs_ranker_merge(
	GPtrArray   *engine_results,
	GHashTable  *weights,
	guint        k
);

void
lrs_ranker_sort(
	GPtrArray  *results
);

G_END_DECLS

#endif /* LRS_RANKER_H */
