/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* bad-abi.c - a module built for another module ABI, which must be refused */

#include <libresearch.h>

G_MODULE_EXPORT guint libresearch_module_abi(void);
G_MODULE_EXPORT GType libresearch_module_register(void);

G_MODULE_EXPORT guint
libresearch_module_abi(void)
{
	return LRS_MODULE_ABI_VERSION + 999;
}

/* never called: the ABI check fails first */
G_MODULE_EXPORT GType
libresearch_module_register(void)
{
	g_error("bad-abi module was registered despite its ABI");
	return G_TYPE_INVALID;
}
