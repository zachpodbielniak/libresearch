/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-calculator.c - a reentrant arithmetic expression evaluator */

#include "lrs-error.h"
#include "infobox/lrs-calculator.h"

#include <math.h>
#include <string.h>

/*
 * Grammar (lowest to highest precedence):
 *
 *   expr    := term (('+' | '-') term)*
 *   term    := unary (('*' | '/' | '%' | '×' | '÷') unary)*
 *   unary   := ('-' | '+') unary | power
 *   power   := postfix ('^' unary)?          right associative: 2^3^2 = 512
 *   postfix := primary '!'*                  factorial
 *   primary := number | constant | function '(' expr ')' | '(' expr ')'
 *
 * Unary minus binds looser than '^', so -2^2 = -4, as in mathematics.
 * '%' is the remainder operator. All state lives in the Parser struct, so
 * concurrent evaluations never interfere (the step log is per call).
 */

#define MAX_DEPTH (64)

typedef struct
{
	const gchar  *input;
	const gchar  *p;
	guint         depth;
	GPtrArray    *steps;   /* gchar*, may be NULL */
	GError      **error;
	gboolean      failed;
} Parser;

static gdouble parse_expr(Parser *parser);
static gdouble parse_unary(Parser *parser);

static void
fail(
	Parser       *parser,
	const gchar  *message
){
	if (!parser->failed)
		g_set_error(parser->error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		            "%s at position %d", message, (gint)(parser->p - parser->input) + 1);
	parser->failed = TRUE;
}

static void
skip_space(
	Parser  *parser
){
	while (*parser->p == ' ' || *parser->p == '\t')
		parser->p++;
}

/* Accepts an ASCII operator or one of its UTF-8 spellings. */
static gboolean
accept(
	Parser       *parser,
	const gchar  *token
){
	gsize len = strlen(token);

	skip_space(parser);
	if (strncmp(parser->p, token, len) == 0) {
		parser->p += len;
		return TRUE;
	}
	return FALSE;
}

/* Formats a number for display: integers without a fraction, otherwise up
 * to 12 significant digits. */
static gchar *
format_number(
	gdouble  value
){
	gchar buf[G_ASCII_DTOSTR_BUF_SIZE];

	if (value == 0.0)
		return g_strdup("0");
	if (fabs(value) < 1e15 && value == floor(value))
		return g_strdup_printf("%.0f", value);
	g_ascii_formatd(buf, sizeof buf, "%.12g", value);
	return g_strdup(buf);
}

static void
record(
	Parser       *parser,
	gdouble       left,
	const gchar  *op,
	gdouble       right,
	gdouble       result
){
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;
	g_autofree gchar *r = NULL;

	if (parser->steps == NULL || parser->failed || parser->steps->len >= 32)
		return;
	a = format_number(left);
	b = format_number(right);
	r = format_number(result);
	g_ptr_array_add(parser->steps, g_strdup_printf("%s %s %s = %s", a, op, b, r));
}

static gdouble
check_finite(
	Parser   *parser,
	gdouble   value
){
	if (isnan(value))
		fail(parser, "result is undefined");
	else if (isinf(value))
		fail(parser, "result is too large");
	return value;
}

static const struct {
	const gchar *name;
	gdouble    (*func)(gdouble);
} functions[] = {
	{ "sqrt", sqrt }, { "cbrt", cbrt }, { "abs", fabs }, { "ln", log },
	{ "log10", log10 }, { "log2", log2 }, { "log", log10 }, { "exp", exp },
	{ "sin", sin }, { "cos", cos }, { "tan", tan }, { "asin", asin },
	{ "acos", acos }, { "atan", atan }, { "floor", floor }, { "ceil", ceil },
	{ "round", round }, { NULL, NULL }
};

static gdouble
parse_primary(
	Parser  *parser
){
	gdouble value;
	guint i;

	skip_space(parser);
	if (parser->failed)
		return 0.0;

	if (accept(parser, "(")) {
		if (++parser->depth > MAX_DEPTH) {
			fail(parser, "expression nested too deeply");
			return 0.0;
		}
		value = parse_expr(parser);
		parser->depth--;
		if (!accept(parser, ")"))
			fail(parser, "missing ')'");
		return value;
	}

	if (g_ascii_isdigit(*parser->p) || (*parser->p == '.' && g_ascii_isdigit(parser->p[1]))) {
		gchar *end;

		value = g_ascii_strtod(parser->p, &end);
		if (end == parser->p) {
			fail(parser, "invalid number");
			return 0.0;
		}
		parser->p = end;
		return value;
	}

	if (g_ascii_isalpha(*parser->p) || strncmp(parser->p, "\xcf\x80", 2) == 0) {
		const gchar *start = parser->p;
		g_autofree gchar *name = NULL;

		if (strncmp(parser->p, "\xcf\x80", 2) == 0) { /* π */
			parser->p += 2;
			return G_PI;
		}
		while (g_ascii_isalnum(*parser->p))
			parser->p++;
		name = g_ascii_strdown(start, parser->p - start);
		if (strcmp(name, "pi") == 0)
			return G_PI;
		if (strcmp(name, "e") == 0)
			return G_E;
		if (strcmp(name, "tau") == 0)
			return 2.0 * G_PI;
		for (i = 0; functions[i].name != NULL; i++) {
			if (strcmp(name, functions[i].name) == 0) {
				gdouble arg;

				if (!accept(parser, "(")) {
					fail(parser, "expected '(' after function name");
					return 0.0;
				}
				if (++parser->depth > MAX_DEPTH) {
					fail(parser, "expression nested too deeply");
					return 0.0;
				}
				arg = parse_expr(parser);
				parser->depth--;
				if (!accept(parser, ")")) {
					fail(parser, "missing ')'");
					return 0.0;
				}
				return check_finite(parser, functions[i].func(arg));
			}
		}
		parser->p = start;
		fail(parser, "unknown name");
		return 0.0;
	}

	fail(parser, *parser->p == '\0' ? "unexpected end of expression" : "unexpected character");
	return 0.0;
}

static gdouble
parse_postfix(
	Parser  *parser
){
	gdouble value = parse_primary(parser);

	while (!parser->failed && accept(parser, "!")) {
		gdouble result = 1.0;
		gdouble n;

		if (value < 0 || value != floor(value) || value > 170) {
			fail(parser, "factorial needs an integer between 0 and 170");
			return 0.0;
		}
		for (n = 2; n <= value; n++)
			result *= n;
		value = result;
	}
	return value;
}

static gdouble
parse_power(
	Parser  *parser
){
	gdouble base = parse_postfix(parser);

	if (!parser->failed && (accept(parser, "^") || accept(parser, "**"))) {
		gdouble exponent;
		gdouble result;

		if (++parser->depth > MAX_DEPTH) {
			fail(parser, "expression nested too deeply");
			return 0.0;
		}
		exponent = parse_unary(parser);
		parser->depth--;
		result = check_finite(parser, pow(base, exponent));
		record(parser, base, "^", exponent, result);
		return result;
	}
	return base;
}

static gdouble
parse_unary(
	Parser  *parser
){
	gdouble value;

	if (++parser->depth > MAX_DEPTH) {
		fail(parser, "expression nested too deeply");
		return 0.0;
	}
	if (accept(parser, "-") || accept(parser, "\xe2\x88\x92")) /* U+2212 minus */
		value = -parse_unary(parser);
	else if (accept(parser, "+"))
		value = parse_unary(parser);
	else
		value = parse_power(parser);
	parser->depth--;
	return value;
}

static gdouble
parse_term(
	Parser  *parser
){
	gdouble value = parse_unary(parser);

	while (!parser->failed) {
		gdouble right;
		gdouble result;

		if (accept(parser, "*") || accept(parser, "\xc3\x97")) { /* × */
			right = parse_unary(parser);
			result = check_finite(parser, value * right);
			record(parser, value, "\xc3\x97", right, result);
		} else if (accept(parser, "/") || accept(parser, "\xc3\xb7")) { /* ÷ */
			right = parse_unary(parser);
			if (!parser->failed && right == 0.0) {
				fail(parser, "division by zero");
				return 0.0;
			}
			result = check_finite(parser, value / right);
			record(parser, value, "\xc3\xb7", right, result);
		} else if (accept(parser, "%")) {
			right = parse_unary(parser);
			if (!parser->failed && right == 0.0) {
				fail(parser, "division by zero");
				return 0.0;
			}
			result = check_finite(parser, fmod(value, right));
			record(parser, value, "mod", right, result);
		} else {
			break;
		}
		value = result;
	}
	return value;
}

static gdouble
parse_expr(
	Parser  *parser
){
	gdouble value = parse_term(parser);

	while (!parser->failed) {
		gdouble right;
		gdouble result;

		if (accept(parser, "+")) {
			right = parse_term(parser);
			result = check_finite(parser, value + right);
			record(parser, value, "+", right, result);
		} else if (accept(parser, "-") || accept(parser, "\xe2\x88\x92")) {
			right = parse_term(parser);
			result = check_finite(parser, value - right);
			record(parser, value, "\xe2\x88\x92", right, result);
		} else {
			break;
		}
		value = result;
	}
	return value;
}

/**
 * lrs_calculator_evaluate:
 * @expression: an arithmetic expression
 * @out_value: (out): the result
 * @out_steps: (out) (optional) (transfer full) (element-type utf8): the
 *   intermediate operations in evaluation order
 * @error: return location for a #GError
 *
 * Evaluates @expression (see the grammar at the top of this file).
 *
 * Returns: %TRUE on success
 */
gboolean
lrs_calculator_evaluate(
	const gchar   *expression,
	gdouble       *out_value,
	GPtrArray    **out_steps,
	GError       **error
){
	Parser parser;
	gdouble value;

	g_return_val_if_fail(expression != NULL, FALSE);
	g_return_val_if_fail(out_value != NULL, FALSE);

	memset(&parser, 0, sizeof parser);
	parser.input = expression;
	parser.p = expression;
	parser.error = error;
	parser.steps = out_steps != NULL ? g_ptr_array_new_with_free_func(g_free) : NULL;

	if (strlen(expression) > 512) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT, "expression too long");
		if (parser.steps != NULL)
			g_ptr_array_unref(parser.steps);
		return FALSE;
	}

	value = parse_expr(&parser);
	skip_space(&parser);
	if (!parser.failed && *parser.p != '\0')
		fail(&parser, "unexpected character");
	if (parser.failed) {
		if (parser.steps != NULL)
			g_ptr_array_unref(parser.steps);
		return FALSE;
	}
	*out_value = value == 0.0 ? 0.0 : value; /* no "-0" */
	if (out_steps != NULL)
		*out_steps = parser.steps;
	return TRUE;
}

/**
 * lrs_calculator_format:
 * @value: a number
 *
 * Returns: (transfer full): @value as the calculator displays it
 */
gchar *
lrs_calculator_format(
	gdouble  value
){
	return format_number(value);
}

/**
 * lrs_calculator_looks_like_expression:
 * @text: a query
 *
 * A cheap pre-filter before evaluating: the text must contain a digit (or
 * a constant) and an operator or function, and nothing but expression
 * characters. "2024" and "covid-19 news" are not expressions.
 *
 * Returns: %TRUE if @text is worth evaluating
 */
gboolean
lrs_calculator_looks_like_expression(
	const gchar  *text
){
	const gchar *p;
	gboolean has_digit = FALSE;
	gboolean has_operator = FALSE;
	gboolean has_function = FALSE;
	guint i;

	if (text == NULL)
		return FALSE;
	for (p = text; *p != '\0'; p++) {
		if (g_ascii_isdigit(*p))
			has_digit = TRUE;
		else if (strchr("+-*/^%!", *p) != NULL)
			has_operator = TRUE;
		else if ((guchar)*p >= 0x80)
			has_operator = TRUE; /* ×, ÷, −, π: validated by the parser */
		else if (!g_ascii_isalpha(*p) && strchr(" .()\t", *p) == NULL)
			return FALSE;
	}
	for (i = 0; functions[i].name != NULL; i++) {
		if (strstr(text, functions[i].name) != NULL)
			has_function = TRUE;
	}
	if (strstr(text, "pi") != NULL)
		has_digit = TRUE;
	return has_digit && (has_operator || has_function);
}
