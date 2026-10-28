/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* no-entry.c - a shared object without the module entry points */

#include <gmodule.h>

G_MODULE_EXPORT gint not_a_module(void);

G_MODULE_EXPORT gint
not_a_module(void)
{
	return 1;
}
