/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-config.h - schema-driven layered configuration */

#ifndef LRS_CONFIG_H
#define LRS_CONFIG_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib-object.h>
#include <yaml-glib.h>
#include "lrs-types.h"

G_BEGIN_DECLS

/**
 * LrsConfigType:
 * @LRS_CONFIG_TYPE_STRING: a string
 * @LRS_CONFIG_TYPE_INT: a bounded 64-bit integer
 * @LRS_CONFIG_TYPE_BOOL: a boolean
 * @LRS_CONFIG_TYPE_DOUBLE: a floating point number
 * @LRS_CONFIG_TYPE_STRV: a list of strings
 * @LRS_CONFIG_TYPE_CHOICE: a string restricted to listed choices
 *
 * Semantic type of a configuration key.
 */
typedef enum
{
	LRS_CONFIG_TYPE_STRING = 0,
	LRS_CONFIG_TYPE_INT,
	LRS_CONFIG_TYPE_BOOL,
	LRS_CONFIG_TYPE_DOUBLE,
	LRS_CONFIG_TYPE_STRV,
	LRS_CONFIG_TYPE_CHOICE
} LrsConfigType;

/**
 * LrsConfigKeyFlags:
 * @LRS_CONFIG_KEY_NONE: no flags
 * @LRS_CONFIG_KEY_SECRET: redacted from dumps and diagnostics
 * @LRS_CONFIG_KEY_RESTART: changing it requires a process restart
 *
 * Flags describing how a key is handled.
 */
typedef enum
{
	LRS_CONFIG_KEY_NONE    = 0,
	LRS_CONFIG_KEY_SECRET  = 1 << 0,
	LRS_CONFIG_KEY_RESTART = 1 << 1
} LrsConfigKeyFlags;

/**
 * LrsConfigKey:
 * @path: dotted key path such as "server.port"
 * @type: semantic type
 * @default_value: default, written as it would appear on the command line
 * @min: lower bound for integers
 * @max: upper bound for integers
 * @choices: (nullable): "|"-separated allowed values for choices
 * @help: one-line description
 * @flags: #LrsConfigKeyFlags
 *
 * One entry of the configuration schema. The schema is the single source
 * of truth for parsing, validation, defaults, the generated example
 * configuration and the reference documentation.
 */
typedef struct
{
	const gchar    *path;
	LrsConfigType   type;
	const gchar    *default_value;
	gint64          min;
	gint64          max;
	const gchar    *choices;
	const gchar    *help;
	guint           flags;
} LrsConfigKey;

#define LRS_TYPE_CONFIG (lrs_config_get_type())
G_DECLARE_FINAL_TYPE(LrsConfig, lrs_config, LRS, CONFIG, GObject)

const LrsConfigKey *
lrs_config_get_schema(
	guint  *n_keys
);

const LrsConfigKey *
lrs_config_lookup_key(
	const gchar  *path
);

LrsConfig *
lrs_config_new(void);

LrsConfig *
lrs_config_copy(
	LrsConfig  *self
);

gboolean
lrs_config_load_file(
	LrsConfig    *self,
	const gchar  *path,
	GError      **error
);

gboolean
lrs_config_load_data(
	LrsConfig    *self,
	const gchar  *data,
	gssize        length,
	const gchar  *source_name,
	GError      **error
);

gboolean
lrs_config_load_layers(
	LrsConfig    *self,
	const gchar  *explicit_path,
	GError      **error
);

gboolean
lrs_config_set_from_string(
	LrsConfig    *self,
	const gchar  *path,
	const gchar  *value,
	GError      **error
);

gboolean
lrs_config_apply_overrides(
	LrsConfig            *self,
	const gchar * const  *assignments,
	GError              **error
);

const gchar *
lrs_config_get_string(
	LrsConfig    *self,
	const gchar  *path
);

gint64
lrs_config_get_int(
	LrsConfig    *self,
	const gchar  *path
);

gboolean
lrs_config_get_bool(
	LrsConfig    *self,
	const gchar  *path
);

gdouble
lrs_config_get_double(
	LrsConfig    *self,
	const gchar  *path
);

const gchar * const *
lrs_config_get_strv(
	LrsConfig    *self,
	const gchar  *path
);

void
lrs_config_set_string(
	LrsConfig    *self,
	const gchar  *path,
	const gchar  *value
);

void
lrs_config_set_int(
	LrsConfig    *self,
	const gchar  *path,
	gint64        value
);

void
lrs_config_set_bool(
	LrsConfig    *self,
	const gchar  *path,
	gboolean      value
);

void
lrs_config_set_strv(
	LrsConfig            *self,
	const gchar          *path,
	const gchar * const  *value
);

gboolean
lrs_config_is_set(
	LrsConfig    *self,
	const gchar  *path
);

YamlMapping *
lrs_config_get_section(
	LrsConfig    *self,
	const gchar  *section
);

YamlNode *
lrs_config_get_section_node(
	LrsConfig    *self,
	const gchar  *section
);

YamlMapping *
lrs_config_get_engine_config(
	LrsConfig    *self,
	const gchar  *engine_id
);

YamlMapping *
lrs_config_get_module_config(
	LrsConfig    *self,
	const gchar  *module_name
);

const gchar * const *
lrs_config_get_sources(
	LrsConfig  *self
);

gchar *
lrs_config_dump(
	LrsConfig  *self,
	gboolean    redact
);

GStrv
lrs_config_diff_restart_keys(
	LrsConfig  *old_config,
	LrsConfig  *new_config
);

gchar *
lrs_config_generate_defaults(void);

gchar *
lrs_config_generate_reference(void);

gchar *
lrs_config_get_user_dir(void);

gchar *
lrs_config_get_cache_dir(
	LrsConfig  *self
);

G_END_DECLS

#endif /* LRS_CONFIG_H */
