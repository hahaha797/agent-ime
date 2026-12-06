#ifndef AGENT_IME_CANDIDATE_POPUP_H
#define AGENT_IME_CANDIDATE_POPUP_H

#include <glib.h>

G_BEGIN_DECLS

typedef struct _CandidatePopup CandidatePopup;

CandidatePopup *candidate_popup_new(void (*select)(gboolean ai, guint index, gpointer data),
                                    gpointer data);
void candidate_popup_update(CandidatePopup *popup,
                            const gchar *const *normal,
                            const gchar *const *labels,
                            guint count,
                            guint highlighted,
                            const gchar *const *predictions,
                            guint prediction_count,
                            const gchar *status,
                            gboolean can_page_up,
                            gboolean can_page_down);
/* IBus screen coordinates are in device pixels; converted to GTK logical pixels. */
void candidate_popup_move(CandidatePopup *popup, gint x, gint y, gint width, gint height);
void candidate_popup_hide(CandidatePopup *popup);
void candidate_popup_free(CandidatePopup *popup);

G_END_DECLS

#endif
