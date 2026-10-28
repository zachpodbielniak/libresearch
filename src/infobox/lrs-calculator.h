/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-calculator.h - a reentrant arithmetic expression evaluator */

#ifndef LRS_CALCULATOR_H
#define LRS_CALCULATOR_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

gboolean
lrs_calculator_evaluate(
	const gchar   *expression,
	gdouble       *out_value,
	GPtrArray    **out_steps,
	GError       **error
);

gchar *
lrs_calculator_format(
	gdouble  value
);

gboolean
lrs_calculator_looks_like_expression(
	const gchar  *text
);

G_END_DECLS

#endif /* LRS_CALCULATOR_H */
