/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* research-render.h - a research run as LQL rows and as HTML */

#ifndef LRS_RESEARCH_RENDER_H
#define LRS_RESEARCH_RENDER_H

#include <libresearch.h>

#include "research-run.h"

G_BEGIN_DECLS

GPtrArray *
lrs_research_columns(void);

LqlTable *
lrs_research_run_to_table(
	LrsResearchRun  *run,
	const gchar     *model
);

gchar *
lrs_research_render_body(
	LrsResearchRun  *run,
	const gchar     *id,
	const gchar     *mount_url,
	const gchar     *model,
	guint            max_turns
);

const gchar *
lrs_research_css(void);

G_END_DECLS

#endif /* LRS_RESEARCH_RENDER_H */
