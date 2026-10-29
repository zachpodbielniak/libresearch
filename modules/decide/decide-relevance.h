/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* decide-relevance.h - asking whether each result is about the query */

#ifndef LRS_DECIDE_RELEVANCE_H
#define LRS_DECIDE_RELEVANCE_H

#include <libresearch.h>
#include <ai-glib.h>

G_BEGIN_DECLS

/**
 * LrsRelevancePolicy:
 * @drop_below: results whose probability is below this are removed
 * @demote: scale the score of kept results by their probability
 * @annotate: record the probability as extra.relevance
 *
 * What a relevance answer does to a result.
 */
typedef struct
{
	gdouble   drop_below;
	gboolean  demote;
	gboolean  annotate;
} LrsRelevancePolicy;

AiDecisionRequest *
lrs_decide_relevance_request(
	const gchar  *query,
	const gchar  *category,
	GPtrArray    *results,
	GError      **error
);

gboolean
lrs_decide_relevance_apply(
	GPtrArray                 *all,
	LrsResult                 *result,
	gdouble                    probability,
	const LrsRelevancePolicy  *policy
);

G_END_DECLS

#endif /* LRS_DECIDE_RELEVANCE_H */
