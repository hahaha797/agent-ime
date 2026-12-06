#ifndef AGENT_IME_PINYIN_CORRECTOR_H
#define AGENT_IME_PINYIN_CORRECTOR_H

#include <glib.h>
#include <rime_api.h>

G_BEGIN_DECLS

typedef struct _PinyinCorrector PinyinCorrector;

typedef struct {
    gchar *text;
    gchar *pinyin;
} PinyinCorrection;

/* Rime must already be initialized. Reads shared_data without changing schemas. */
PinyinCorrector *pinyin_corrector_new(RimeApi *api, const gchar *shared_data);

/* Owns its PinyinCorrection entries. A zero limit means two suggestions.
 * Queries must run on the same thread as the other Rime API calls. */
GPtrArray *pinyin_corrector_query(PinyinCorrector *self, const gchar *input, guint limit);

void pinyin_corrector_free(PinyinCorrector *self);

G_END_DECLS

#endif
