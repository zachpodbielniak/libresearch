/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-infobox-builtin.c - the instant answers shipped with libresearch */

#include "lrs-error.h"
#include "infobox/lrs-infobox-builtin.h"
#include "infobox/lrs-calculator.h"
#include "core/lrs-json-path.h"
#include "core/lrs-text.h"
#include "core/lrs-url.h"

#include <math.h>
#include <string.h>

/*
 * Every built-in provider is an instance of one small GObject class whose
 * behaviour comes from a table of callbacks. Local providers (calculator,
 * units, colour, timestamp) implement compute; network providers
 * (currency, Wikipedia, dictionary) implement fetch.
 */

typedef struct _LrsBuiltinInfobox LrsBuiltinInfobox;

typedef gboolean     (*MatchFunc)   (LrsQuery *query);
typedef LrsInfobox * (*ComputeFunc) (LrsQuery *query, GError **error);
typedef void         (*FetchFunc)   (LrsBuiltinInfobox *self, LrsHttpClient *http,
                                     LrsCache *cache, LrsQuery *query, GTask *task);

typedef struct
{
	const gchar  *id;
	MatchFunc     matches;
	ComputeFunc   compute;
	FetchFunc     fetch;
} BuiltinSpec;

struct _LrsBuiltinInfobox
{
	GObject             parent_instance;
	const BuiltinSpec  *spec;
};

#define LRS_TYPE_BUILTIN_INFOBOX (lrs_builtin_infobox_get_type())
G_DECLARE_FINAL_TYPE(LrsBuiltinInfobox, lrs_builtin_infobox, LRS, BUILTIN_INFOBOX, GObject)

static void lrs_builtin_infobox_iface_init(LrsInfoboxProviderInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LrsBuiltinInfobox, lrs_builtin_infobox, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(LRS_TYPE_INFOBOX_PROVIDER, lrs_builtin_infobox_iface_init))

#define WIKIMEDIA_UA "libresearch/" LRS_VERSION_STRING " (metasearch; +https://git.podbielniak.com/zachpodbielniak/libresearch)"

/* ------------------------------------------------------------------------ */
/* Shared helpers                                                           */
/* ------------------------------------------------------------------------ */

/* Strips a leading trigger phrase such as "calc " or "= ". */
static const gchar *
skip_prefix(
	const gchar          *text,
	const gchar * const  *prefixes
){
	guint i;

	for (i = 0; prefixes[i] != NULL; i++) {
		gsize len = strlen(prefixes[i]);

		if (g_ascii_strncasecmp(text, prefixes[i], len) == 0)
			return text + len;
	}
	return text;
}

typedef struct
{
	LrsCache  *cache;
	gchar     *url;
	gint64     ttl;
} JsonFetch;

static void
json_fetch_free(
	gpointer  data
){
	JsonFetch *fetch = data;

	g_clear_object(&fetch->cache);
	g_free(fetch->url);
	g_free(fetch);
}

static void
on_json_fetched(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(GTask) task = user_data;
	JsonFetch *fetch = g_task_get_task_data(task);
	g_autoptr(GBytes) body = NULL;
	g_autoptr(JsonParser) parser = NULL;
	GError *error = NULL;
	SoupMessage *message;
	gsize length;
	const gchar *data;

	body = lrs_http_client_send_finish(LRS_HTTP_CLIENT(source), result, &error);
	if (body == NULL) {
		g_task_return_error(task, error);
		return;
	}
	message = g_object_get_data(G_OBJECT(task), "message");
	if (soup_message_get_status(message) != SOUP_STATUS_OK) {
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_HTTP, "HTTP %u from %s",
		                        soup_message_get_status(message), fetch->url);
		return;
	}
	data = g_bytes_get_data(body, &length);
	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, data, (gssize)length, &error)) {
		g_task_return_error(task, error);
		return;
	}
	if (fetch->cache != NULL)
		lrs_cache_store(fetch->cache, "infobox", fetch->url, body, "application/json", NULL);
	g_task_return_pointer(task, json_node_copy(json_parser_get_root(parser)),
	                      (GDestroyNotify)json_node_unref);
}

/* GETs a JSON document through the cache and the shared client. */
static void
fetch_json_async(
	LrsHttpClient        *http,
	LrsCache             *cache,
	const gchar          *url,
	gint64                ttl,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	GTask *task;
	JsonFetch *fetch;
	SoupMessage *message;
	LrsHttpOptions options;

	task = g_task_new(NULL, cancellable, callback, user_data);
	fetch = g_new0(JsonFetch, 1);
	fetch->cache = cache != NULL ? g_object_ref(cache) : NULL;
	fetch->url = g_strdup(url);
	fetch->ttl = ttl;
	g_task_set_task_data(task, fetch, json_fetch_free);

	if (cache != NULL) {
		g_autoptr(GBytes) cached = lrs_cache_lookup(cache, "infobox", url, ttl, NULL);

		if (cached != NULL) {
			g_autoptr(JsonParser) parser = json_parser_new();
			gsize length;
			const gchar *data = g_bytes_get_data(cached, &length);

			if (json_parser_load_from_data(parser, data, (gssize)length, NULL)) {
				g_task_return_pointer(task, json_node_copy(json_parser_get_root(parser)),
				                      (GDestroyNotify)json_node_unref);
				g_object_unref(task);
				return;
			}
		}
	}

	message = soup_message_new("GET", url);
	if (message == NULL) {
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT, "bad URL %s", url);
		g_object_unref(task);
		return;
	}
	soup_message_headers_replace(soup_message_get_request_headers(message), "User-Agent", WIKIMEDIA_UA);
	soup_message_headers_replace(soup_message_get_request_headers(message), "Accept", "application/json");
	g_object_set_data_full(G_OBJECT(task), "message", message, g_object_unref);
	lrs_http_client_options_init(&options);
	options.timeout_ms = 4000;
	options.max_bytes = 2 * 1024 * 1024;
	lrs_http_client_send_async(http, message, &options, cancellable, on_json_fetched, task);
}

static JsonNode *
fetch_json_finish(
	GAsyncResult  *result,
	GError       **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* Language code for Wikimedia hosts: "en" from "en-US"; defaults to en. */
static gchar *
wiki_language(
	LrsQuery  *query
){
	const gchar *lang = query->language != NULL ? query->language : "en";
	gsize len = strcspn(lang, "-_");
	gsize i;

	if (len < 2 || len > 3)
		return g_strdup("en");
	for (i = 0; i < len; i++) {
		if (!g_ascii_isalpha(lang[i]))
			return g_strdup("en");
	}
	return g_ascii_strdown(lang, (gssize)len);
}

/* ------------------------------------------------------------------------ */
/* Calculator                                                               */
/* ------------------------------------------------------------------------ */

static const gchar * const calc_prefixes[] = { "calc ", "calculate ", "= ", "=", NULL };

static gboolean
calculator_matches(
	LrsQuery  *query
){
	const gchar *expr = skip_prefix(query->text, calc_prefixes);

	return lrs_calculator_looks_like_expression(expr);
}

static LrsInfobox *
calculator_compute(
	LrsQuery  *query,
	GError   **error
){
	g_autoptr(GPtrArray) steps = NULL;
	g_autofree gchar *expr = NULL;
	g_autofree gchar *text = NULL;
	LrsInfobox *box;
	gdouble value;
	guint i;

	(void)error;
	expr = g_strstrip(g_strdup(skip_prefix(query->text, calc_prefixes)));
	/* not an expression after all: no answer rather than an error */
	if (!lrs_calculator_evaluate(expr, &value, &steps, NULL))
		return NULL;
	text = lrs_calculator_format(value);
	box = lrs_infobox_new("calculator", text);
	box->subtitle = g_strdup_printf("%s =", expr);
	for (i = 0; steps != NULL && i < steps->len; i++)
		lrs_infobox_add_fact(box, i == 0 ? "Steps" : "", g_ptr_array_index(steps, i));
	return box;
}

/* ------------------------------------------------------------------------ */
/* Unit conversion                                                          */
/* ------------------------------------------------------------------------ */

typedef enum
{
	DIM_LENGTH, DIM_MASS, DIM_VOLUME, DIM_TIME, DIM_AREA, DIM_DATA, DIM_SPEED, DIM_TEMP
} Dimension;

typedef struct
{
	const gchar  *names;   /* "|"-separated, first is canonical display */
	Dimension     dim;
	gdouble       factor;  /* to the dimension's base unit */
} Unit;

static const Unit units[] = {
	{ "mm|millimeter|millimeters|millimetre|millimetres", DIM_LENGTH, 0.001 },
	{ "cm|centimeter|centimeters|centimetre|centimetres", DIM_LENGTH, 0.01 },
	{ "m|meter|meters|metre|metres", DIM_LENGTH, 1.0 },
	{ "km|kilometer|kilometers|kilometre|kilometres", DIM_LENGTH, 1000.0 },
	{ "in|inch|inches", DIM_LENGTH, 0.0254 },
	{ "ft|foot|feet", DIM_LENGTH, 0.3048 },
	{ "yd|yard|yards", DIM_LENGTH, 0.9144 },
	{ "mi|mile|miles", DIM_LENGTH, 1609.344 },
	{ "nmi|nautical mile|nauticalmile|nauticalmiles", DIM_LENGTH, 1852.0 },
	{ "mg|milligram|milligrams", DIM_MASS, 1e-6 },
	{ "g|gram|grams", DIM_MASS, 0.001 },
	{ "kg|kilogram|kilograms|kilo|kilos", DIM_MASS, 1.0 },
	{ "t|tonne|tonnes|ton|tons", DIM_MASS, 1000.0 },
	{ "oz|ounce|ounces", DIM_MASS, 0.028349523125 },
	{ "lb|lbs|pound|pounds", DIM_MASS, 0.45359237 },
	{ "st|stone|stones", DIM_MASS, 6.35029318 },
	{ "ml|milliliter|milliliters|millilitre|millilitres", DIM_VOLUME, 0.001 },
	{ "l|liter|liters|litre|litres", DIM_VOLUME, 1.0 },
	{ "gal|gallon|gallons", DIM_VOLUME, 3.785411784 },
	{ "qt|quart|quarts", DIM_VOLUME, 0.946352946 },
	{ "pt|pint|pints", DIM_VOLUME, 0.473176473 },
	{ "cup|cups", DIM_VOLUME, 0.2365882365 },
	{ "floz|fl oz|fluid ounce|fluid ounces", DIM_VOLUME, 0.0295735295625 },
	{ "tbsp|tablespoon|tablespoons", DIM_VOLUME, 0.01478676478125 },
	{ "tsp|teaspoon|teaspoons", DIM_VOLUME, 0.00492892159375 },
	{ "ms|millisecond|milliseconds", DIM_TIME, 0.001 },
	{ "s|sec|second|seconds", DIM_TIME, 1.0 },
	{ "min|minute|minutes", DIM_TIME, 60.0 },
	{ "h|hr|hour|hours", DIM_TIME, 3600.0 },
	{ "day|days", DIM_TIME, 86400.0 },
	{ "week|weeks", DIM_TIME, 604800.0 },
	{ "year|years|yr", DIM_TIME, 31557600.0 },
	{ "m2|sqm|square meter|square meters", DIM_AREA, 1.0 },
	{ "km2|square kilometer|square kilometers", DIM_AREA, 1e6 },
	{ "ft2|sqft|square foot|square feet", DIM_AREA, 0.09290304 },
	{ "ha|hectare|hectares", DIM_AREA, 10000.0 },
	{ "acre|acres", DIM_AREA, 4046.8564224 },
	{ "B|byte|bytes", DIM_DATA, 1.0 },
	{ "KB|kilobyte|kilobytes", DIM_DATA, 1e3 },
	{ "MB|megabyte|megabytes", DIM_DATA, 1e6 },
	{ "GB|gigabyte|gigabytes", DIM_DATA, 1e9 },
	{ "TB|terabyte|terabytes", DIM_DATA, 1e12 },
	{ "KiB|kibibyte|kibibytes", DIM_DATA, 1024.0 },
	{ "MiB|mebibyte|mebibytes", DIM_DATA, 1048576.0 },
	{ "GiB|gibibyte|gibibytes", DIM_DATA, 1073741824.0 },
	{ "TiB|tebibyte|tebibytes", DIM_DATA, 1099511627776.0 },
	{ "m/s|mps", DIM_SPEED, 1.0 },
	{ "km/h|kmh|kph", DIM_SPEED, 1.0 / 3.6 },
	{ "mph", DIM_SPEED, 0.44704 },
	{ "kn|knot|knots", DIM_SPEED, 0.514444444 },
	{ "C|celsius|\xc2\xb0""c|degc", DIM_TEMP, 0.0 },
	{ "F|fahrenheit|\xc2\xb0""f|degf", DIM_TEMP, 1.0 },
	{ "K|kelvin", DIM_TEMP, 2.0 },
	{ NULL, DIM_LENGTH, 0.0 }
};

/* Data units are case-sensitive (Mb vs MB); everything else is not. */
static const Unit *
find_unit(
	const gchar  *name
){
	guint i;

	for (i = 0; units[i].names != NULL; i++) {
		g_auto(GStrv) names = g_strsplit(units[i].names, "|", -1);
		guint j;

		for (j = 0; names[j] != NULL; j++) {
			gboolean equal = units[i].dim == DIM_DATA && j == 0 ?
				strcmp(names[j], name) == 0 : g_ascii_strcasecmp(names[j], name) == 0;

			if (equal)
				return &units[i];
		}
	}
	return NULL;
}

static gchar *
unit_display(
	const Unit  *unit
){
	const gchar *bar = strchr(unit->names, '|');

	return bar != NULL ? g_strndup(unit->names, (gsize)(bar - unit->names)) : g_strdup(unit->names);
}

static gdouble
temp_to_kelvin(
	gint     kind,
	gdouble  value
){
	if (kind == 0)
		return value + 273.15;
	if (kind == 1)
		return (value - 32.0) * 5.0 / 9.0 + 273.15;
	return value;
}

static gdouble
temp_from_kelvin(
	gint     kind,
	gdouble  value
){
	if (kind == 0)
		return value - 273.15;
	if (kind == 1)
		return (value - 273.15) * 9.0 / 5.0 + 32.0;
	return value;
}

/**
 * lrs_units_convert:
 * @value: the amount
 * @from: source unit name or alias
 * @to: target unit name or alias
 * @out_value: (out): converted amount
 * @out_from_name: (out) (optional) (transfer full): canonical source unit
 * @out_to_name: (out) (optional) (transfer full): canonical target unit
 * @error: return location for a #GError
 *
 * Returns: %TRUE if both units are known and share a dimension
 */
gboolean
lrs_units_convert(
	gdouble       value,
	const gchar  *from,
	const gchar  *to,
	gdouble      *out_value,
	gchar       **out_from_name,
	gchar       **out_to_name,
	GError      **error
){
	const Unit *a = find_unit(from);
	const Unit *b = find_unit(to);

	if (a == NULL || b == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT, "unknown unit '%s'",
		            a == NULL ? from : to);
		return FALSE;
	}
	if (a->dim != b->dim) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		            "cannot convert %s to %s", from, to);
		return FALSE;
	}
	if (a->dim == DIM_TEMP)
		*out_value = temp_from_kelvin((gint)b->factor, temp_to_kelvin((gint)a->factor, value));
	else
		*out_value = value * a->factor / b->factor;
	if (out_from_name != NULL)
		*out_from_name = unit_display(a);
	if (out_to_name != NULL)
		*out_to_name = unit_display(b);
	return TRUE;
}

/**
 * lrs_conversion_parse:
 * @text: a query like "10 km to mi" or "100usd in eur"
 * @out_value: (out): the amount
 * @out_from: (out) (transfer full): the source unit
 * @out_to: (out) (transfer full): the target unit
 *
 * Returns: %TRUE if @text has the shape "<number> <unit> to|in|as|= <unit>"
 */
gboolean
lrs_conversion_parse(
	const gchar  *text,
	gdouble      *out_value,
	gchar       **out_from,
	gchar       **out_to
){
	static GRegex *regex = NULL;
	g_autoptr(GMatchInfo) match = NULL;
	g_autofree gchar *number = NULL;
	gchar *end;

	if (g_once_init_enter(&regex)) {
		GRegex *compiled = g_regex_new(
			"^\\s*(?:convert\\s+)?(-?[0-9][0-9,]*(?:\\.[0-9]+)?|-?\\.[0-9]+)\\s*"
			"([A-Za-z\xc2\xb0/][A-Za-z\xc2\xb0/0-9 ]*?)\\s+"
			"(?:to|in|into|as|=|->|\xe2\x86\x92)\\s+([A-Za-z\xc2\xb0/][A-Za-z\xc2\xb0/0-9 ]*?)\\s*$",
			G_REGEX_CASELESS | G_REGEX_OPTIMIZE, 0, NULL);

		g_once_init_leave(&regex, compiled);
	}
	if (text == NULL || !g_regex_match(regex, text, 0, &match))
		return FALSE;
	number = g_match_info_fetch(match, 1);
	{
		/* thousands separators */
		gchar *src;
		gchar *dst;

		for (src = dst = number; *src != '\0'; src++) {
			if (*src != ',')
				*dst++ = *src;
		}
		*dst = '\0';
	}
	*out_value = g_ascii_strtod(number, &end);
	if (end == number)
		return FALSE;
	*out_from = g_match_info_fetch(match, 2);
	*out_to = g_match_info_fetch(match, 3);
	return TRUE;
}

static gboolean
units_matches(
	LrsQuery  *query
){
	g_autofree gchar *from = NULL;
	g_autofree gchar *to = NULL;
	gdouble value;

	gdouble converted;

	if (!lrs_conversion_parse(query->text, &value, &from, &to))
		return FALSE;
	/* only claim queries we can answer: known units of one dimension */
	return lrs_units_convert(value, from, to, &converted, NULL, NULL, NULL);
}

static LrsInfobox *
units_compute(
	LrsQuery  *query,
	GError   **error
){
	g_autofree gchar *from = NULL;
	g_autofree gchar *to = NULL;
	g_autofree gchar *from_name = NULL;
	g_autofree gchar *to_name = NULL;
	g_autofree gchar *in = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *title = NULL;
	gdouble value;
	gdouble converted;
	LrsInfobox *box;

	(void)error;
	if (!lrs_conversion_parse(query->text, &value, &from, &to) ||
	    !lrs_units_convert(value, from, to, &converted, &from_name, &to_name, NULL))
		return NULL;
	in = lrs_calculator_format(value);
	out = lrs_calculator_format(round(converted * 1e6) / 1e6);
	title = g_strdup_printf("%s %s", out, to_name);
	box = lrs_infobox_new("units", title);
	box->subtitle = g_strdup_printf("%s %s =", in, from_name);
	return box;
}

/* ------------------------------------------------------------------------ */
/* Colour                                                                   */
/* ------------------------------------------------------------------------ */

/**
 * lrs_colour_parse:
 * @text: "#rgb", "#rrggbb" or "rgb(r, g, b)"
 * @out_r: (out): red
 * @out_g: (out): green
 * @out_b: (out): blue
 *
 * Returns: %TRUE if @text is a colour
 */
gboolean
lrs_colour_parse(
	const gchar  *text,
	guint8       *out_r,
	guint8       *out_g,
	guint8       *out_b
){
	g_autofree gchar *t = NULL;
	gsize len;
	guint i;

	if (text == NULL)
		return FALSE;
	t = g_strstrip(g_ascii_strdown(text, -1));
	if (t[0] == '#') {
		len = strlen(t + 1);
		if (len != 3 && len != 6)
			return FALSE;
		for (i = 1; i <= len; i++) {
			if (!g_ascii_isxdigit(t[i]))
				return FALSE;
		}
		if (len == 3) {
			*out_r = (guint8)(g_ascii_xdigit_value(t[1]) * 17);
			*out_g = (guint8)(g_ascii_xdigit_value(t[2]) * 17);
			*out_b = (guint8)(g_ascii_xdigit_value(t[3]) * 17);
		} else {
			*out_r = (guint8)(g_ascii_xdigit_value(t[1]) * 16 + g_ascii_xdigit_value(t[2]));
			*out_g = (guint8)(g_ascii_xdigit_value(t[3]) * 16 + g_ascii_xdigit_value(t[4]));
			*out_b = (guint8)(g_ascii_xdigit_value(t[5]) * 16 + g_ascii_xdigit_value(t[6]));
		}
		return TRUE;
	}
	if (g_str_has_prefix(t, "rgb(") && g_str_has_suffix(t, ")")) {
		g_autofree gchar *inner = g_strndup(t + 4, strlen(t) - 5);
		g_auto(GStrv) parts = g_strsplit(inner, ",", -1);
		guint64 v[3];

		if (g_strv_length(parts) != 3)
			return FALSE;
		for (i = 0; i < 3; i++) {
			if (!g_ascii_string_to_unsigned(g_strstrip(parts[i]), 10, 0, 255, &v[i], NULL))
				return FALSE;
		}
		*out_r = (guint8)v[0];
		*out_g = (guint8)v[1];
		*out_b = (guint8)v[2];
		return TRUE;
	}
	return FALSE;
}

static gboolean
colour_matches(
	LrsQuery  *query
){
	guint8 r, g, b;

	return lrs_colour_parse(query->text, &r, &g, &b);
}

static LrsInfobox *
colour_compute(
	LrsQuery  *query,
	GError   **error
){
	gdouble rf, gf, bf, max, min, h, s, l, d, c, m, y, k;
	guint8 r, g, b;
	g_autofree gchar *hex = NULL;
	g_autofree gchar *rgb = NULL;
	g_autofree gchar *hsl = NULL;
	g_autofree gchar *cmyk = NULL;
	LrsInfobox *box;

	(void)error;
	if (!lrs_colour_parse(query->text, &r, &g, &b))
		return NULL;
	rf = r / 255.0;
	gf = g / 255.0;
	bf = b / 255.0;
	max = MAX(rf, MAX(gf, bf));
	min = MIN(rf, MIN(gf, bf));
	l = (max + min) / 2.0;
	d = max - min;
	h = 0.0;
	s = 0.0;
	if (d > 0.0) {
		s = d / (1.0 - fabs(2.0 * l - 1.0));
		if (max == rf)
			h = 60.0 * fmod((gf - bf) / d, 6.0);
		else if (max == gf)
			h = 60.0 * ((bf - rf) / d + 2.0);
		else
			h = 60.0 * ((rf - gf) / d + 4.0);
		if (h < 0)
			h += 360.0;
	}
	k = 1.0 - max;
	c = k < 1.0 ? (1.0 - rf - k) / (1.0 - k) : 0.0;
	m = k < 1.0 ? (1.0 - gf - k) / (1.0 - k) : 0.0;
	y = k < 1.0 ? (1.0 - bf - k) / (1.0 - k) : 0.0;

	hex = g_strdup_printf("#%02x%02x%02x", r, g, b);
	rgb = g_strdup_printf("rgb(%u, %u, %u)", r, g, b);
	hsl = g_strdup_printf("hsl(%.0f, %.0f%%, %.0f%%)", h, s * 100.0, l * 100.0);
	cmyk = g_strdup_printf("cmyk(%.0f%%, %.0f%%, %.0f%%, %.0f%%)", c * 100, m * 100, y * 100, k * 100);

	box = lrs_infobox_new("colour", hex);
	box->swatch = g_strdup(hex);
	lrs_infobox_add_fact(box, "HEX", hex);
	lrs_infobox_add_fact(box, "RGB", rgb);
	lrs_infobox_add_fact(box, "HSL", hsl);
	lrs_infobox_add_fact(box, "CMYK", cmyk);
	return box;
}

/* ------------------------------------------------------------------------ */
/* UNIX timestamps                                                          */
/* ------------------------------------------------------------------------ */

static gboolean
parse_timestamp_query(
	const gchar  *text,
	gint64       *out_ts,
	gboolean     *out_now
){
	static const gchar * const words[] = { "unix ", "epoch ", "timestamp ", NULL };
	g_autofree gchar *lower = g_ascii_strdown(text, -1);
	const gchar *rest;
	gchar *end;

	g_strstrip(lower);
	*out_now = FALSE;
	if (g_strcmp0(lower, "unix time") == 0 || g_strcmp0(lower, "epoch time") == 0 ||
	    g_strcmp0(lower, "unix timestamp") == 0 || g_strcmp0(lower, "timestamp now") == 0 ||
	    g_strcmp0(lower, "utc time") == 0 || g_strcmp0(lower, "time utc") == 0) {
		*out_now = TRUE;
		*out_ts = g_get_real_time() / G_USEC_PER_SEC;
		return TRUE;
	}
	rest = skip_prefix(lower, words);
	if (rest == lower)
		return FALSE;
	*out_ts = g_ascii_strtoll(rest, &end, 10);
	if (end == rest || *end != '\0')
		return FALSE;
	if (*out_ts > 100000000000LL) /* milliseconds */
		*out_ts /= 1000;
	return TRUE;
}

static gboolean
timestamp_matches(
	LrsQuery  *query
){
	gint64 ts;
	gboolean now;

	return parse_timestamp_query(query->text, &ts, &now);
}

static LrsInfobox *
timestamp_compute(
	LrsQuery  *query,
	GError   **error
){
	g_autoptr(GDateTime) dt = NULL;
	g_autofree gchar *iso = NULL;
	g_autofree gchar *human = NULL;
	g_autofree gchar *epoch = NULL;
	gint64 ts;
	gboolean now;
	LrsInfobox *box;

	(void)error;
	if (!parse_timestamp_query(query->text, &ts, &now))
		return NULL;
	dt = g_date_time_new_from_unix_utc(ts);
	if (dt == NULL)
		return NULL;
	iso = g_date_time_format_iso8601(dt);
	human = g_date_time_format(dt, "%A, %d %B %Y %H:%M:%S UTC");
	epoch = g_strdup_printf("%" G_GINT64_FORMAT, ts);
	box = lrs_infobox_new("timestamp", now ? epoch : iso);
	box->subtitle = g_strdup(now ? "Current UNIX time" : "UNIX timestamp");
	lrs_infobox_add_fact(box, "UTC", human);
	lrs_infobox_add_fact(box, "ISO 8601", iso);
	lrs_infobox_add_fact(box, "UNIX", epoch);
	return box;
}

/* ------------------------------------------------------------------------ */
/* Currency (open.er-api.com, cached)                                       */
/* ------------------------------------------------------------------------ */

static const gchar * const currencies[] = {
	"USD", "EUR", "GBP", "JPY", "CNY", "CHF", "CAD", "AUD", "NZD", "SEK", "NOK",
	"DKK", "PLN", "CZK", "HUF", "RON", "BGN", "ISK", "TRY", "RUB", "UAH", "INR",
	"IDR", "KRW", "SGD", "HKD", "TWD", "THB", "MYR", "PHP", "VND", "BRL", "MXN",
	"ARS", "CLP", "COP", "ZAR", "EGP", "ILS", "AED", "SAR", "NGN", "KES", NULL
};

static gboolean
currency_parse(
	const gchar  *text,
	gdouble      *out_value,
	gchar       **out_from,
	gchar       **out_to
){
	g_autofree gchar *from = NULL;
	g_autofree gchar *to = NULL;

	if (!lrs_conversion_parse(text, out_value, &from, &to))
		return FALSE;
	*out_from = g_ascii_strup(g_strstrip(from), -1);
	*out_to = g_ascii_strup(g_strstrip(to), -1);
	if (!g_strv_contains(currencies, *out_from) || !g_strv_contains(currencies, *out_to)) {
		g_clear_pointer(out_from, g_free);
		g_clear_pointer(out_to, g_free);
		return FALSE;
	}
	return TRUE;
}

static gboolean
currency_matches(
	LrsQuery  *query
){
	g_autofree gchar *from = NULL;
	g_autofree gchar *to = NULL;
	gdouble value;

	return currency_parse(query->text, &value, &from, &to);
}

static void
on_rates(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(GTask) task = user_data;
	LrsQuery *query = g_task_get_task_data(task);
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *from = NULL;
	g_autofree gchar *to = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *rate_text = NULL;
	g_autofree gchar *amount = NULL;
	g_autofree gchar *converted_text = NULL;
	g_autofree gchar *title = NULL;
	g_autofree gchar *updated = NULL;
	GError *error = NULL;
	JsonNode *rate_node;
	gdouble value;
	gdouble rate;
	LrsInfobox *box;

	(void)source;
	root = fetch_json_finish(result, &error);
	if (root == NULL) {
		g_task_return_error(task, error);
		return;
	}
	if (!currency_parse(query->text, &value, &from, &to)) {
		g_task_return_pointer(task, NULL, NULL);
		return;
	}
	path = g_strdup_printf("rates.%s", to);
	rate_node = lrs_json_path_lookup(root, path);
	if (rate_node == NULL || !JSON_NODE_HOLDS_VALUE(rate_node)) {
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_PARSE, "no %s rate", to);
		return;
	}
	rate = json_node_get_double(rate_node);
	amount = lrs_calculator_format(value);
	converted_text = g_strdup_printf("%.2f", value * rate);
	rate_text = g_strdup_printf("1 %s = %.6g %s", from, rate, to);
	title = g_strdup_printf("%s %s", converted_text, to);
	box = lrs_infobox_new("currency", title);
	box->subtitle = g_strdup_printf("%s %s =", amount, from);
	lrs_infobox_add_fact(box, "Rate", rate_text);
	updated = lrs_json_path_get_text(root, "time_last_update_utc");
	if (updated != NULL)
		lrs_infobox_add_fact(box, "Updated", updated);
	box->url = g_strdup("https://www.exchangerate-api.com");
	g_task_return_pointer(task, box, (GDestroyNotify)lrs_infobox_unref);
}

static void
currency_fetch(
	LrsBuiltinInfobox  *self,
	LrsHttpClient      *http,
	LrsCache           *cache,
	LrsQuery           *query,
	GTask              *task
){
	g_autofree gchar *from = NULL;
	g_autofree gchar *to = NULL;
	g_autofree gchar *url = NULL;
	gdouble value;

	(void)self;
	if (!currency_parse(query->text, &value, &from, &to)) {
		g_task_return_pointer(task, NULL, NULL);
		g_object_unref(task);
		return;
	}
	url = g_strdup_printf("https://open.er-api.com/v6/latest/%s", from);
	g_task_set_task_data(task, lrs_query_ref(query), (GDestroyNotify)lrs_query_unref);
	fetch_json_async(http, cache, url, 6 * 3600, g_task_get_cancellable(task), on_rates, task);
}

/* ------------------------------------------------------------------------ */
/* Wikipedia (REST search + page summary)                                   */
/* ------------------------------------------------------------------------ */

static gboolean
wikipedia_matches(
	LrsQuery  *query
){
	glong len = g_utf8_strlen(query->text, -1);

	return query->category == LRS_CATEGORY_WEB && len >= 2 && len <= 80 &&
	       !lrs_calculator_looks_like_expression(query->text);
}

/*
 * A summary is only shown when its title shares most words with the query,
 * so a search for "how to compile glib on fedora" does not get a random
 * article about Fedora.
 */
static gboolean
title_relevant(
	const gchar  *title,
	const gchar  *query
){
	g_autofree gchar *t = g_utf8_strdown(title, -1);
	g_autofree gchar *q = g_utf8_strdown(query, -1);
	g_auto(GStrv) words = g_strsplit_set(t, " _-,.()", -1);
	guint total = 0;
	guint hits = 0;
	guint i;

	for (i = 0; words[i] != NULL; i++) {
		if (strlen(words[i]) < 2)
			continue;
		total++;
		if (strstr(q, words[i]) != NULL)
			hits++;
	}
	return total > 0 && hits * 2 >= total + (total > 2 ? 1 : 0) &&
	       g_strv_length(words) <= 8;
}

typedef struct
{
	LrsQuery       *query;
	LrsHttpClient  *http;
	LrsCache       *cache;
	gchar          *lang;
} WikiData;

static void
wiki_data_free(
	gpointer  data
){
	WikiData *w = data;

	lrs_query_unref(w->query);
	g_clear_object(&w->http);
	g_clear_object(&w->cache);
	g_free(w->lang);
	g_free(w);
}

static void
on_wiki_summary(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(GTask) task = user_data;
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *type = NULL;
	g_autofree gchar *title = NULL;
	g_autofree gchar *extract = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *image = NULL;
	GError *error = NULL;
	LrsInfobox *box;

	(void)source;
	root = fetch_json_finish(result, &error);
	if (root == NULL) {
		g_task_return_error(task, error);
		return;
	}
	type = lrs_json_path_get_text(root, "type");
	title = lrs_json_path_get_text(root, "title");
	extract = lrs_json_path_get_text(root, "extract");
	if (title == NULL || extract == NULL || g_strcmp0(type, "disambiguation") == 0) {
		g_task_return_pointer(task, NULL, NULL);
		return;
	}
	url = lrs_json_path_get_text(root, "content_urls.desktop.page");
	image = lrs_json_path_get_text(root, "thumbnail.source");
	box = lrs_infobox_new("wikipedia", title);
	box->subtitle = lrs_json_path_get_text(root, "description");
	box->body = lrs_text_truncate(extract, 480);
	box->url = lrs_url_is_http(url) ? g_steal_pointer(&url) : NULL;
	box->image = lrs_url_is_http(image) ? g_steal_pointer(&image) : NULL;
	g_task_return_pointer(task, box, (GDestroyNotify)lrs_infobox_unref);
}

static void
on_wiki_search(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	GTask *task = user_data;
	WikiData *w = g_task_get_task_data(task);
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *key = NULL;
	g_autofree gchar *title = NULL;
	g_autofree gchar *escaped = NULL;
	g_autofree gchar *url = NULL;
	GError *error = NULL;

	(void)source;
	root = fetch_json_finish(result, &error);
	if (root == NULL) {
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	key = lrs_json_path_get_text(root, "pages[0].key");
	title = lrs_json_path_get_text(root, "pages[0].title");
	if (key == NULL || title == NULL || !title_relevant(title, w->query->text)) {
		g_task_return_pointer(task, NULL, NULL);
		g_object_unref(task);
		return;
	}
	escaped = g_uri_escape_string(key, NULL, FALSE);
	url = g_strdup_printf("https://%s.wikipedia.org/api/rest_v1/page/summary/%s", w->lang, escaped);
	fetch_json_async(w->http, w->cache, url, 86400, g_task_get_cancellable(task),
	                 on_wiki_summary, task);
}

static void
wikipedia_fetch(
	LrsBuiltinInfobox  *self,
	LrsHttpClient      *http,
	LrsCache           *cache,
	LrsQuery           *query,
	GTask              *task
){
	g_autofree gchar *escaped = NULL;
	g_autofree gchar *url = NULL;
	WikiData *w;

	(void)self;
	w = g_new0(WikiData, 1);
	w->query = lrs_query_ref(query);
	w->http = g_object_ref(http);
	w->cache = cache != NULL ? g_object_ref(cache) : NULL;
	w->lang = wiki_language(query);
	g_task_set_task_data(task, w, wiki_data_free);
	escaped = g_uri_escape_string(query->text, NULL, FALSE);
	url = g_strdup_printf("https://%s.wikipedia.org/w/rest.php/v1/search/title?q=%s&limit=1",
	                      w->lang, escaped);
	fetch_json_async(http, cache, url, 86400, g_task_get_cancellable(task), on_wiki_search, task);
}

/* ------------------------------------------------------------------------ */
/* Dictionary (Wiktionary REST definitions)                                 */
/* ------------------------------------------------------------------------ */

static gchar *
dictionary_word(
	const gchar  *text
){
	static const gchar * const prefixes[] = {
		"define ", "definition of ", "meaning of ", "dictionary ", "what does ", NULL
	};
	static const gchar * const suffixes[] = { " definition", " meaning", " define", " mean", NULL };
	g_autofree gchar *lower = g_utf8_strdown(text, -1);
	const gchar *rest;
	gchar *word;
	guint i;

	g_strstrip(lower);
	rest = skip_prefix(lower, prefixes);
	word = g_strdup(rest);
	for (i = 0; suffixes[i] != NULL; i++) {
		if (g_str_has_suffix(word, suffixes[i])) {
			word[strlen(word) - strlen(suffixes[i])] = '\0';
			break;
		}
	}
	if (rest == lower && suffixes[i] == NULL) {
		g_free(word);
		return NULL; /* no trigger phrase */
	}
	g_strstrip(word);
	if (word[0] == '\0' || strchr(word, ' ') != NULL || g_utf8_strlen(word, -1) > 40) {
		g_free(word);
		return NULL;
	}
	return word;
}

static gboolean
dictionary_matches(
	LrsQuery  *query
){
	g_autofree gchar *word = dictionary_word(query->text);

	return word != NULL;
}

static void
on_definition(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(GTask) task = user_data;
	const gchar *word = g_task_get_task_data(task);
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(GPtrArray) senses = NULL;
	GError *error = NULL;
	LrsInfobox *box;
	guint i;

	(void)source;
	root = fetch_json_finish(result, &error);
	if (root == NULL) {
		/* Wiktionary answers 404 for unknown words: no infobox, no error */
		if (g_error_matches(error, LRS_ERROR, LRS_ERROR_HTTP)) {
			g_error_free(error);
			g_task_return_pointer(task, NULL, NULL);
			return;
		}
		g_task_return_error(task, error);
		return;
	}
	senses = lrs_json_path_select(root, "en");
	if (senses->len == 0 || !JSON_NODE_HOLDS_ARRAY((JsonNode *)g_ptr_array_index(senses, 0))) {
		g_task_return_pointer(task, NULL, NULL);
		return;
	}
	box = lrs_infobox_new("dictionary", word);
	box->url = g_strdup_printf("https://en.wiktionary.org/wiki/%s", word);
	{
		JsonArray *array = json_node_get_array(g_ptr_array_index(senses, 0));

		for (i = 0; i < json_array_get_length(array) && box->fact_keys->len < 6; i++) {
			JsonNode *entry = json_array_get_element(array, i);
			g_autofree gchar *pos = lrs_json_path_get_text(entry, "partOfSpeech");
			g_autofree gchar *raw = lrs_json_path_get_text(entry, "definitions[0].definition");
			g_autofree gchar *definition = raw != NULL ? lrs_text_strip_html(raw) : NULL;

			if (pos != NULL && definition != NULL && definition[0] != '\0')
				lrs_infobox_add_fact(box, pos, definition);
		}
	}
	if (box->fact_keys->len == 0) {
		lrs_infobox_unref(box);
		g_task_return_pointer(task, NULL, NULL);
		return;
	}
	g_task_return_pointer(task, box, (GDestroyNotify)lrs_infobox_unref);
}

static void
dictionary_fetch(
	LrsBuiltinInfobox  *self,
	LrsHttpClient      *http,
	LrsCache           *cache,
	LrsQuery           *query,
	GTask              *task
){
	g_autofree gchar *word = dictionary_word(query->text);
	g_autofree gchar *escaped = NULL;
	g_autofree gchar *url = NULL;

	(void)self;
	if (word == NULL) {
		g_task_return_pointer(task, NULL, NULL);
		g_object_unref(task);
		return;
	}
	escaped = g_uri_escape_string(word, NULL, FALSE);
	url = g_strdup_printf("https://en.wiktionary.org/api/rest_v1/page/definition/%s", escaped);
	g_task_set_task_data(task, g_steal_pointer(&word), g_free);
	fetch_json_async(http, cache, url, 7 * 86400, g_task_get_cancellable(task), on_definition, task);
}

/* ------------------------------------------------------------------------ */
/* The provider class                                                       */
/* ------------------------------------------------------------------------ */

static const BuiltinSpec builtin_specs[] = {
	{ "calculator", calculator_matches, calculator_compute, NULL },
	{ "units", units_matches, units_compute, NULL },
	{ "currency", currency_matches, NULL, currency_fetch },
	{ "colour", colour_matches, colour_compute, NULL },
	{ "timestamp", timestamp_matches, timestamp_compute, NULL },
	{ "dictionary", dictionary_matches, NULL, dictionary_fetch },
	{ "wikipedia", wikipedia_matches, NULL, wikipedia_fetch },
};

static const gchar *
builtin_get_id(
	LrsInfoboxProvider  *provider
){
	return LRS_BUILTIN_INFOBOX(provider)->spec->id;
}

static gboolean
builtin_matches(
	LrsInfoboxProvider  *provider,
	LrsQuery            *query
){
	return LRS_BUILTIN_INFOBOX(provider)->spec->matches(query);
}

static LrsInfobox *
builtin_compute(
	LrsInfoboxProvider  *provider,
	LrsQuery            *query,
	GError             **error
){
	const BuiltinSpec *spec = LRS_BUILTIN_INFOBOX(provider)->spec;

	if (spec->compute == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_MODULE, "%s needs fetch", spec->id);
		return NULL;
	}
	return spec->compute(query, error);
}

static void
builtin_fetch_async(
	LrsInfoboxProvider   *provider,
	LrsHttpClient        *http,
	LrsCache             *cache,
	LrsQuery             *query,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	LrsBuiltinInfobox *self = LRS_BUILTIN_INFOBOX(provider);
	GTask *task;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, builtin_fetch_async);
	if (self->spec->fetch != NULL) {
		/* the fetch function owns @task from here */
		self->spec->fetch(self, http, cache, query, task);
		return;
	}
	{
		GError *error = NULL;
		LrsInfobox *box = self->spec->compute(query, &error);

		if (error != NULL)
			g_task_return_error(task, error);
		else
			g_task_return_pointer(task, box, (GDestroyNotify)lrs_infobox_unref);
		g_object_unref(task);
	}
}

static LrsInfobox *
builtin_fetch_finish(
	LrsInfoboxProvider  *provider,
	GAsyncResult        *result,
	GError             **error
){
	g_return_val_if_fail(g_task_is_valid(result, provider), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
lrs_builtin_infobox_iface_init(LrsInfoboxProviderInterface *iface)
{
	iface->get_id = builtin_get_id;
	iface->matches = builtin_matches;
	iface->compute = builtin_compute;
	iface->fetch_async = builtin_fetch_async;
	iface->fetch_finish = builtin_fetch_finish;
}

static void
lrs_builtin_infobox_class_init(LrsBuiltinInfoboxClass *klass)
{
	(void)klass;
}

static void
lrs_builtin_infobox_init(LrsBuiltinInfobox *self)
{
	(void)self;
}

/**
 * lrs_infobox_builtin_new_all:
 *
 * Returns: (transfer full) (element-type LrsInfoboxProvider): one instance
 *   of every built-in provider, in display priority order
 */
GPtrArray *
lrs_infobox_builtin_new_all(void)
{
	GPtrArray *out;
	guint i;

	out = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < G_N_ELEMENTS(builtin_specs); i++) {
		LrsBuiltinInfobox *provider = g_object_new(LRS_TYPE_BUILTIN_INFOBOX, NULL);

		provider->spec = &builtin_specs[i];
		g_ptr_array_add(out, provider);
	}
	return out;
}
