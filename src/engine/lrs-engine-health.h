/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-engine-health.h - per-engine statistics and suspension */

#ifndef LRS_ENGINE_HEALTH_H
#define LRS_ENGINE_HEALTH_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <json-glib/json-glib.h>
#include "lrs-types.h"

G_BEGIN_DECLS

/**
 * LrsEngineStats:
 * @engine_id: the engine id
 * @attempts: searches that queried the engine
 * @successes: attempts that ended OK or EMPTY
 * @failures: attempts that failed
 * @consecutive_failures: failures since the last success
 * @suspensions: how many times the engine has been suspended
 * @suspended_until: UNIX time the suspension ends, 0 when not suspended
 * @avg_latency_ms: exponential moving average of answer latency
 * @last_state: the most recent outcome
 * @last_error: (nullable): the most recent failure message
 * @last_used: UNIX time of the last attempt
 *
 * A snapshot of one engine's health.
 */
typedef struct
{
	gchar           *engine_id;
	guint64          attempts;
	guint64          successes;
	guint64          failures;
	guint            consecutive_failures;
	guint            suspensions;
	gint64           suspended_until;
	gdouble          avg_latency_ms;
	LrsEngineState   last_state;
	gchar           *last_error;
	gint64           last_used;
} LrsEngineStats;

GType lrs_engine_stats_get_type(void) G_GNUC_CONST;
#define LRS_TYPE_ENGINE_STATS (lrs_engine_stats_get_type())

LrsEngineStats *
lrs_engine_stats_copy(
	const LrsEngineStats  *stats
);

void
lrs_engine_stats_free(
	LrsEngineStats  *stats
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LrsEngineStats, lrs_engine_stats_free)

#define LRS_TYPE_ENGINE_HEALTH (lrs_engine_health_get_type())
G_DECLARE_FINAL_TYPE(LrsEngineHealth, lrs_engine_health, LRS, ENGINE_HEALTH, GObject)

LrsEngineHealth *
lrs_engine_health_new(
	guint  suspend_base_s,
	guint  suspend_max_s,
	guint  failures_before_suspend
);

void
lrs_engine_health_record(
	LrsEngineHealth  *self,
	const gchar      *engine_id,
	LrsEngineState    state,
	gint64            latency_ms,
	const gchar      *message
);

gboolean
lrs_engine_health_is_suspended(
	LrsEngineHealth  *self,
	const gchar      *engine_id,
	gint64           *out_remaining_s
);

void
lrs_engine_health_reset(
	LrsEngineHealth  *self,
	const gchar      *engine_id
);

LrsEngineStats *
lrs_engine_health_get_stats(
	LrsEngineHealth  *self,
	const gchar      *engine_id
);

void
lrs_engine_health_set_clock(
	LrsEngineHealth  *self,
	gint64          (*now_func)(void)
);

JsonNode *
lrs_engine_stats_to_json(
	const LrsEngineStats  *stats
);

G_END_DECLS

#endif /* LRS_ENGINE_HEALTH_H */
