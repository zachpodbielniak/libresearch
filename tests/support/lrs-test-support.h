/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-test-support.h - shared helpers for the hermetic test suite */

#ifndef LRS_TEST_SUPPORT_H
#define LRS_TEST_SUPPORT_H

#include <libresearch.h>

G_BEGIN_DECLS

/*
 * Tests never touch the network. Engines under test are pointed at an
 * LrsTestServer: a SoupServer on 127.0.0.1 with an ephemeral port serving
 * canned responses (fixture files or literals), optionally delayed, and
 * counting hits so caching can be asserted.
 */

typedef struct _LrsTestServer LrsTestServer;

LrsTestServer *lrs_test_server_new          (void);
void           lrs_test_server_free         (LrsTestServer *server);
void           lrs_test_server_add          (LrsTestServer *server, const gchar *path, guint status,
                                             const gchar *content_type, const gchar *body);
void           lrs_test_server_add_fixture  (LrsTestServer *server, const gchar *path, guint status,
                                             const gchar *content_type, const gchar *fixture);
void           lrs_test_server_add_redirect (LrsTestServer *server, const gchar *path, const gchar *location);
void           lrs_test_server_set_delay    (LrsTestServer *server, const gchar *path, guint delay_ms);
gchar *        lrs_test_server_url          (LrsTestServer *server, const gchar *path);
guint          lrs_test_server_hits         (LrsTestServer *server, const gchar *path);
const gchar *  lrs_test_server_last_body    (LrsTestServer *server, const gchar *path);
const gchar *  lrs_test_server_last_auth    (LrsTestServer *server, const gchar *path);
const gchar *  lrs_test_server_base         (LrsTestServer *server);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LrsTestServer, lrs_test_server_free)

gchar *        lrs_test_fixture_path        (const gchar *relative);
GBytes *       lrs_test_fixture_bytes       (const gchar *relative);
LrsEngine *    lrs_test_builtin_engine      (const gchar *id);
LrsConfig *    lrs_test_config              (const gchar *yaml);
LrsContext *   lrs_test_context             (const gchar *yaml);

GAsyncResult * lrs_test_wait                (GAsyncResult **slot);
void           lrs_test_store_result        (GObject *source, GAsyncResult *result, gpointer user_data);
void           lrs_test_iterate             (guint ms);

guint          lrs_test_http               (const gchar *method, const gchar *url,
                                            const gchar * const *headers, const gchar *body,
                                            const gchar *content_type, gchar **out_body,
                                            SoupMessageHeaders **out_headers);

gboolean       lrs_test_live                (void);
void           lrs_test_init                (int *argc, char ***argv);
void           lrs_test_allow_warnings      (void);

G_END_DECLS

#endif /* LRS_TEST_SUPPORT_H */
