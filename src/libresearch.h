/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* libresearch.h - the umbrella header; include only this one */

#ifndef LIBRESEARCH_H
#define LIBRESEARCH_H

#define LRS_INSIDE

#include <glib.h>
#include <glib-object.h>
#include <gio/gio.h>
#include <gmodule.h>
#include <libsoup/soup.h>
#include <json-glib/json-glib.h>
#include <yaml-glib.h>
#include <lql.h>

#include "lrs-version.h"
#include "lrs-types.h"
#include "lrs-error.h"
#include "model/lrs-model.h"
#include "model/lrs-constraint.h"
#include "core/lrs-url.h"
#include "core/lrs-text.h"
#include "core/lrs-template.h"
#include "core/lrs-json-path.h"
#include "config/lrs-config.h"
#include "config/lrs-secret.h"
#include "cache/lrs-cache.h"
#include "net/lrs-ip-filter.h"
#include "net/lrs-proxy-pool.h"
#include "net/lrs-http-client.h"
#include "net/lrs-safe-fetch.h"
#include "engine/lrs-engine.h"
#include "engine/lrs-declarative-engine.h"
#include "engine/lrs-engine-health.h"
#include "lens/lrs-lens.h"
#include "bang/lrs-bang-table.h"
#include "interfaces/lrs-interfaces.h"
#include "interfaces/lrs-web-extension.h"
#include "infobox/lrs-calculator.h"
#include "infobox/lrs-infobox-builtin.h"
#include "extract/lrs-extractor.h"
#include "reader/lrs-reader.h"
#include "module/lrs-module.h"
#include "module/lrs-module-manager.h"
#include "module/lrs-script-loader.h"
#include "core/lrs-ranker.h"
#include "core/lrs-context.h"
#include "core/lrs-search-service.h"
#include "core/lrs-serialize.h"
#include "lql/lrs-lql.h"
#include "lql/lrs-lql-research.h"
#include "lql/lrs-lql-read.h"
#include "core/lrs-saved.h"

#undef LRS_INSIDE

#endif /* LIBRESEARCH_H */
