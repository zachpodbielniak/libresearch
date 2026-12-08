/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-lql-read.h - the `read "url"` LQL source command */

#ifndef LRS_LQL_READ_H
#define LRS_LQL_READ_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <lql.h>
#include "lrs-types.h"

G_BEGIN_DECLS

LqlSource *
lrs_lql_read_source_new(
	LrsContext  *context
);

G_END_DECLS

#endif /* LRS_LQL_READ_H */
