/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-error.c - the libresearch error domain */

#include "lrs-error.h"

G_DEFINE_QUARK(lrs-error-quark, lrs_error)

/**
 * lrs_error_code_to_string:
 * @code: a #LrsError value
 *
 * Maps an error code to the stable machine-readable name used in the
 * REST API's `{"error":{"code": ...}}` envelope and CLI JSON errors.
 *
 * Returns: (transfer none): the code name, "unknown" for foreign codes
 */
const gchar *
lrs_error_code_to_string(
	gint  code
){
	switch ((LrsError)code) {
	case LRS_ERROR_INVALID_ARGUMENT:    return "invalid_argument";
	case LRS_ERROR_CONFIG:              return "config";
	case LRS_ERROR_PARSE:               return "parse";
	case LRS_ERROR_NETWORK:             return "network";
	case LRS_ERROR_HTTP:                return "http";
	case LRS_ERROR_BLOCKED:             return "blocked";
	case LRS_ERROR_FORBIDDEN:           return "forbidden";
	case LRS_ERROR_NOT_FOUND:           return "not_found";
	case LRS_ERROR_MODULE:              return "module";
	case LRS_ERROR_TIMEOUT:             return "timeout";
	case LRS_ERROR_TOO_LARGE:           return "too_large";
	case LRS_ERROR_ALL_ENGINES_FAILED:  return "all_engines_failed";
	case LRS_ERROR_NO_ENGINES:          return "no_engines";
	default:                            return "unknown";
	}
}
