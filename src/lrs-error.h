/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-error.h - the libresearch error domain */

#ifndef LRS_ERROR_H
#define LRS_ERROR_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

/**
 * LRS_ERROR:
 *
 * Error domain for libresearch. Errors in this domain carry a
 * #LrsError code.
 */
#define LRS_ERROR (lrs_error_quark())

/**
 * LrsError:
 * @LRS_ERROR_INVALID_ARGUMENT: a caller-supplied value was malformed
 * @LRS_ERROR_CONFIG: configuration could not be loaded or validated
 * @LRS_ERROR_PARSE: a document could not be parsed
 * @LRS_ERROR_NETWORK: a transport-level failure
 * @LRS_ERROR_HTTP: the remote answered with an unexpected HTTP status
 * @LRS_ERROR_BLOCKED: the remote refused the request (captcha, 403, 429)
 * @LRS_ERROR_FORBIDDEN: a policy refused the operation (SSRF guard, auth)
 * @LRS_ERROR_NOT_FOUND: the named entity does not exist
 * @LRS_ERROR_MODULE: a module or plugin failed to load or activate
 * @LRS_ERROR_TIMEOUT: the operation did not finish in time
 * @LRS_ERROR_TOO_LARGE: a body exceeded its configured size limit
 * @LRS_ERROR_ALL_ENGINES_FAILED: no selected engine produced an answer
 * @LRS_ERROR_NO_ENGINES: no enabled engine serves the requested category
 *
 * Error codes in the %LRS_ERROR domain.
 */
typedef enum
{
	LRS_ERROR_INVALID_ARGUMENT = 1,
	LRS_ERROR_CONFIG,
	LRS_ERROR_PARSE,
	LRS_ERROR_NETWORK,
	LRS_ERROR_HTTP,
	LRS_ERROR_BLOCKED,
	LRS_ERROR_FORBIDDEN,
	LRS_ERROR_NOT_FOUND,
	LRS_ERROR_MODULE,
	LRS_ERROR_TIMEOUT,
	LRS_ERROR_TOO_LARGE,
	LRS_ERROR_ALL_ENGINES_FAILED,
	LRS_ERROR_NO_ENGINES
} LrsError;

GQuark lrs_error_quark(void);

const gchar *
lrs_error_code_to_string(
	gint  code
);

G_END_DECLS

#endif /* LRS_ERROR_H */
