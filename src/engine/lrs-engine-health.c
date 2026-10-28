/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-engine-health.c - per-engine statistics and suspension */

#include "engine/lrs-engine-health.h"

/*
 * Suspension policy, in the spirit of SearXNG:
 *
 * - BLOCKED (captcha, 403, 429, 503) suspends immediately: hammering an
 *   engine that has started refusing us only extends the ban. The first
 *   suspension lasts suspend_base seconds and doubles on each repeat, up
 *   to suspend_max.
 * - TIMEOUT, FETCH_ERROR and PARSE_MISMATCH suspend after
 *   failures_before_suspend consecutive failures, with the same backoff.
 * - OK or EMPTY resets the consecutive count and the backoff exponent.
 */

G_DEFINE_BOXED_TYPE(LrsEngineStats, lrs_engine_stats, lrs_engine_stats_copy, lrs_engine_stats_free)

typedef struct
{
	LrsEngineStats stats;
} Entry;

struct _LrsEngineHealth
{
	GObject      parent_instance;

	GHashTable  *entries;   /* id -> Entry */
	guint        suspend_base_s;
	guint        suspend_max_s;
	guint        failures_before_suspend;
	gint64     (*now)(void);
	GMutex       lock;
};

G_DEFINE_FINAL_TYPE(LrsEngineHealth, lrs_engine_health, G_TYPE_OBJECT)

static gint64
real_now(void)
{
	return g_get_real_time() / G_USEC_PER_SEC;
}

static void
entry_free(
	gpointer  data
){
	Entry *entry = data;

	g_free(entry->stats.engine_id);
	g_free(entry->stats.last_error);
	g_free(entry);
}

static void
lrs_engine_health_finalize(GObject *object)
{
	LrsEngineHealth *self = LRS_ENGINE_HEALTH(object);

	g_hash_table_unref(self->entries);
	g_mutex_clear(&self->lock);
	G_OBJECT_CLASS(lrs_engine_health_parent_class)->finalize(object);
}

static void
lrs_engine_health_class_init(LrsEngineHealthClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = lrs_engine_health_finalize;
}

static void
lrs_engine_health_init(LrsEngineHealth *self)
{
	self->entries = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, entry_free);
	self->now = real_now;
	g_mutex_init(&self->lock);
}

/**
 * lrs_engine_health_new:
 * @suspend_base_s: first suspension length
 * @suspend_max_s: longest suspension
 * @failures_before_suspend: consecutive soft failures before suspending
 *
 * Returns: (transfer full): a new tracker
 */
LrsEngineHealth *
lrs_engine_health_new(
	guint  suspend_base_s,
	guint  suspend_max_s,
	guint  failures_before_suspend
){
	LrsEngineHealth *self;

	self = g_object_new(LRS_TYPE_ENGINE_HEALTH, NULL);
	self->suspend_base_s = MAX(suspend_base_s, 1);
	self->suspend_max_s = MAX(suspend_max_s, self->suspend_base_s);
	self->failures_before_suspend = MAX(failures_before_suspend, 1);
	return self;
}

/**
 * lrs_engine_health_set_clock: (skip)
 * @self: a #LrsEngineHealth
 * @now_func: (nullable): returns UNIX seconds; %NULL restores
 *   the real clock
 *
 * Replaces the clock, for tests.
 */
void
lrs_engine_health_set_clock(
	LrsEngineHealth  *self,
	gint64          (*now_func)(void)
){
	g_return_if_fail(LRS_IS_ENGINE_HEALTH(self));
	self->now = now_func != NULL ? now_func : real_now;
}

static Entry *
get_entry_locked(
	LrsEngineHealth  *self,
	const gchar      *engine_id
){
	Entry *entry = g_hash_table_lookup(self->entries, engine_id);

	if (entry == NULL) {
		entry = g_new0(Entry, 1);
		entry->stats.engine_id = g_strdup(engine_id);
		g_hash_table_insert(self->entries, entry->stats.engine_id, entry);
	}
	return entry;
}

static void
suspend_locked(
	LrsEngineHealth  *self,
	Entry            *entry,
	gint64            now
){
	guint64 duration;
	guint shift;

	shift = MIN(entry->stats.suspensions, 20u);
	duration = (guint64)self->suspend_base_s << shift;
	if (duration > self->suspend_max_s)
		duration = self->suspend_max_s;
	entry->stats.suspensions++;
	entry->stats.suspended_until = now + (gint64)duration;
	g_message("engine %s suspended for %" G_GUINT64_FORMAT " s (%s)",
	          entry->stats.engine_id, duration, lrs_engine_state_to_string(entry->stats.last_state));
}

/**
 * lrs_engine_health_record:
 * @self: a #LrsEngineHealth
 * @engine_id: the engine
 * @state: the outcome
 * @latency_ms: time to the outcome
 * @message: (nullable): failure detail
 *
 * Records one attempt. SUSPENDED and CANCELLED outcomes are not attempts
 * and are ignored.
 */
void
lrs_engine_health_record(
	LrsEngineHealth  *self,
	const gchar      *engine_id,
	LrsEngineState    state,
	gint64            latency_ms,
	const gchar      *message
){
	Entry *entry;
	gint64 now;

	g_return_if_fail(LRS_IS_ENGINE_HEALTH(self));
	g_return_if_fail(engine_id != NULL);

	if (state == LRS_ENGINE_STATE_SUSPENDED || state == LRS_ENGINE_STATE_CANCELLED)
		return;

	now = self->now();
	g_mutex_lock(&self->lock);
	entry = get_entry_locked(self, engine_id);
	entry->stats.attempts++;
	entry->stats.last_state = state;
	entry->stats.last_used = now;

	if (!lrs_engine_state_is_failure(state)) {
		entry->stats.successes++;
		entry->stats.consecutive_failures = 0;
		entry->stats.suspensions = 0;
		entry->stats.suspended_until = 0;
		entry->stats.avg_latency_ms = entry->stats.successes == 1 ? (gdouble)latency_ms :
			0.8 * entry->stats.avg_latency_ms + 0.2 * (gdouble)latency_ms;
		g_mutex_unlock(&self->lock);
		return;
	}

	entry->stats.failures++;
	entry->stats.consecutive_failures++;
	g_free(entry->stats.last_error);
	entry->stats.last_error = g_strdup(message);
	if (state == LRS_ENGINE_STATE_BLOCKED ||
	    entry->stats.consecutive_failures >= self->failures_before_suspend) {
		suspend_locked(self, entry, now);
		entry->stats.consecutive_failures = 0;
	}
	g_mutex_unlock(&self->lock);
}

/**
 * lrs_engine_health_is_suspended:
 * @self: a #LrsEngineHealth
 * @engine_id: the engine
 * @out_remaining_s: (out) (optional): seconds left
 *
 * Returns: %TRUE if the engine should be skipped now
 */
gboolean
lrs_engine_health_is_suspended(
	LrsEngineHealth  *self,
	const gchar      *engine_id,
	gint64           *out_remaining_s
){
	Entry *entry;
	gint64 now;
	gboolean suspended;

	g_return_val_if_fail(LRS_IS_ENGINE_HEALTH(self), FALSE);

	now = self->now();
	g_mutex_lock(&self->lock);
	entry = g_hash_table_lookup(self->entries, engine_id);
	suspended = entry != NULL && entry->stats.suspended_until > now;
	if (out_remaining_s != NULL)
		*out_remaining_s = suspended ? entry->stats.suspended_until - now : 0;
	g_mutex_unlock(&self->lock);
	return suspended;
}

/**
 * lrs_engine_health_reset:
 * @self: a #LrsEngineHealth
 * @engine_id: (nullable): the engine, or %NULL for all
 *
 * Forgets statistics and lifts suspensions.
 */
void
lrs_engine_health_reset(
	LrsEngineHealth  *self,
	const gchar      *engine_id
){
	g_return_if_fail(LRS_IS_ENGINE_HEALTH(self));
	g_mutex_lock(&self->lock);
	if (engine_id == NULL)
		g_hash_table_remove_all(self->entries);
	else
		g_hash_table_remove(self->entries, engine_id);
	g_mutex_unlock(&self->lock);
}

/**
 * lrs_engine_health_get_stats:
 * @self: a #LrsEngineHealth
 * @engine_id: the engine
 *
 * Returns: (transfer full): a snapshot (zeroed for an unused engine)
 */
LrsEngineStats *
lrs_engine_health_get_stats(
	LrsEngineHealth  *self,
	const gchar      *engine_id
){
	LrsEngineStats *copy;
	Entry *entry;

	g_return_val_if_fail(LRS_IS_ENGINE_HEALTH(self), NULL);

	copy = g_new0(LrsEngineStats, 1);
	g_mutex_lock(&self->lock);
	entry = g_hash_table_lookup(self->entries, engine_id);
	if (entry != NULL) {
		*copy = entry->stats;
		copy->last_error = g_strdup(entry->stats.last_error);
		if (copy->suspended_until <= self->now())
			copy->suspended_until = 0;
	}
	copy->engine_id = g_strdup(engine_id);
	g_mutex_unlock(&self->lock);
	return copy;
}

/**
 * lrs_engine_stats_copy:
 * @stats: a snapshot
 *
 * Returns: (transfer full): a copy
 */
LrsEngineStats *
lrs_engine_stats_copy(
	const LrsEngineStats  *stats
){
	LrsEngineStats *copy;

	g_return_val_if_fail(stats != NULL, NULL);
	copy = g_new0(LrsEngineStats, 1);
	*copy = *stats;
	copy->engine_id = g_strdup(stats->engine_id);
	copy->last_error = g_strdup(stats->last_error);
	return copy;
}

/**
 * lrs_engine_stats_free:
 * @stats: (transfer full): a snapshot
 *
 * Frees a snapshot.
 */
void
lrs_engine_stats_free(
	LrsEngineStats  *stats
){
	if (stats == NULL)
		return;
	g_free(stats->engine_id);
	g_free(stats->last_error);
	g_free(stats);
}

/**
 * lrs_engine_stats_to_json:
 * @stats: a snapshot
 *
 * Returns: (transfer full): the snapshot as a JSON object
 */
JsonNode *
lrs_engine_stats_to_json(
	const LrsEngineStats  *stats
){
	g_autoptr(JsonBuilder) builder = json_builder_new();

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "attempts");
	json_builder_add_int_value(builder, (gint64)stats->attempts);
	json_builder_set_member_name(builder, "successes");
	json_builder_add_int_value(builder, (gint64)stats->successes);
	json_builder_set_member_name(builder, "failures");
	json_builder_add_int_value(builder, (gint64)stats->failures);
	json_builder_set_member_name(builder, "success_rate");
	json_builder_add_double_value(builder, stats->attempts > 0 ?
		(gdouble)stats->successes / (gdouble)stats->attempts : 0.0);
	json_builder_set_member_name(builder, "avg_latency_ms");
	json_builder_add_int_value(builder, (gint64)(stats->avg_latency_ms + 0.5));
	json_builder_set_member_name(builder, "suspended");
	json_builder_add_boolean_value(builder, stats->suspended_until > 0);
	json_builder_set_member_name(builder, "suspended_until");
	if (stats->suspended_until > 0)
		json_builder_add_int_value(builder, stats->suspended_until);
	else
		json_builder_add_null_value(builder);
	json_builder_set_member_name(builder, "last_state");
	if (stats->attempts > 0)
		json_builder_add_string_value(builder, lrs_engine_state_to_string(stats->last_state));
	else
		json_builder_add_null_value(builder);
	json_builder_set_member_name(builder, "last_error");
	if (stats->last_error != NULL)
		json_builder_add_string_value(builder, stats->last_error);
	else
		json_builder_add_null_value(builder);
	json_builder_end_object(builder);
	return json_builder_get_root(builder);
}
