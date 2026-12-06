/*
 * ps3recomp - the title's message dialogs, for the port's own UI
 *
 * On the console the system software draws what a title opens with
 * cellMsgDialogOpen2: its message, its buttons or progress bars, over the
 * game. The HLE (cellMsgDialog.c) draws nothing: it answers a dialog with
 * buttons in the player's place, and lets one without buttons wait for the
 * title or answers it at once (MSGDIALOG_NOBUTTON_WAITS). A title that stops
 * on an error -- a disc read error, say -- opens a dialog with no buttons and
 * waits for the player to quit: with nothing drawn, the player sees a black
 * screen. A port that shows the dialogs registers a listener here and is told
 * what the title asks to be shown, and when the title takes it down.
 */

#ifndef PS3RECOMP_MSGDIALOG_HOST_H
#define PS3RECOMP_MSGDIALOG_HOST_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    MSGDIALOG_HOST_OPEN = 1,      /* the title opened a dialog */
    MSGDIALOG_HOST_PROGRESS = 2,  /* its progress bar's text or value changed */
    MSGDIALOG_HOST_CLOSE = 3      /* it was taken down */
};

typedef struct MsgDialogHostEvent {
    int         event;      /* MSGDIALOG_HOST_* */
    uint32_t    type;       /* the dialog's CELL_MSGDIALOG_TYPE_* bits (cellMsgDialog.h) */
    const char* text;       /* OPEN: the message; PROGRESS: the bar's text, or NULL if only its value
                             * changed. UTF-8, valid during the call only */
    int32_t     answered;   /* OPEN: the button the HLE answers with in the player's place
                             * (CELL_MSGDIALOG_BUTTON_*: NONE for a dialog without buttons), or
                             * CELL_MSGDIALOG_BUTTON_INVALID (0) when the dialog waits for the
                             * title to take it down */
    uint32_t    bar;        /* PROGRESS: which bar, 0 or 1 */
    uint32_t    percent;    /* PROGRESS: its value, 0 to 100 */
    int         by_title;   /* CLOSE: 1 the title's cellMsgDialogClose or Abort; 0 the HLE's (a
                             * dialog without buttons dismissed after its grace period) */
} MsgDialogHostEvent;

typedef void (*msgdialog_host_listener)(const MsgDialogHostEvent* e, void* user);

/* Called on the title's thread that opened, changed or closed the dialog,
 * before the HLE returns to it. A dialog the HLE answered at once is
 * reported closed only when the title takes it down (cellMsgDialogClose or
 * Abort, which titles also call before they open another): on the console
 * it would be on the screen until then. An OPEN replaces whatever dialog was
 * up. NULL removes the listener. */
void msgdialog_host_set_listener(msgdialog_host_listener fn, void* user);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_MSGDIALOG_HOST_H */
