/* The port's listener for the title's message dialogs (msgdialog_host.h): what
 * it is told, and that the answers the title gets are what they were.
 * macOS: clang -std=gnu17 -I include libs/system/tests/test_msgdialog_host.c
 * libs/system/cellSysutil.c -Wl,-dead_strip -pthread -o /tmp/test_msgdialog_host && /tmp/test_msgdialog_host */
#include "../cellMsgDialog.c"
#include <stdlib.h>

uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void np_psnr_pump(void) {}
void ps3_np_eula_tick(void) {}

static unsigned failures, calls, events;
static u64 last_result;
static MsgDialogHostEvent last;
static char last_text[128];
static int last_user_ok;
#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); failures++; \
} } while (0)

static void callback(u32 opd, u64 result, u64 user, u64 c, u64 d,
                     u64 e, u64 f, u64 g, u64 h)
{
    (void)opd; (void)user; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h;
    calls++; last_result=result;
}

static void listener(const MsgDialogHostEvent* e, void* user)
{
    events++;
    last = *e;
    last_user_ok = user == (void*)0x55;
    snprintf(last_text, sizeof last_text, "%s", e->text ? e->text : "(null)");
    last.text = last_text;
}

int main(void)
{
    vm_base=calloc(1,65536);
    if (!vm_base) return 2;
    memcpy(vm_base+0x200,"There was a read error.",24);
    memcpy(vm_base+0x300,"Save now?",10);
    memcpy(vm_base+0x400,"Installing",11);
    memcpy(vm_base+0x500,"Half way",9);
    g_ps3_guest_caller=callback;
    msgdialog_host_set_listener(listener,(void*)0x55);

    /* A dialog without buttons the player cannot cancel (a disc read error's 0x81): shown, answered NONE at once
     * as before. */
    CHECK(cellMsgDialogAbort()==CELL_OK);
    CHECK(events==0);
    CHECK(cellMsgDialogOpen2(CELL_MSGDIALOG_TYPE_SE_TYPE_NORMAL|CELL_MSGDIALOG_TYPE_DISABLE_CANCEL_ON,
        (void*)0x200,(void*)0x100,(void*)0x1234,NULL)==CELL_OK);
    CHECK(events==1 && last.event==MSGDIALOG_HOST_OPEN && last_user_ok);
    CHECK(last.type==0x81 && !strcmp(last_text,"There was a read error."));
    CHECK(last.answered==CELL_MSGDIALOG_BUTTON_NONE);
    cellSysutilCheckCallback();
    CHECK(calls==1 && last_result==(u64)(int64_t)CELL_MSGDIALOG_BUTTON_NONE);
    /* answered, it is still up for the port until the title takes it down */
    CHECK(cellMsgDialogAbort()==CELL_OK);
    CHECK(events==2 && last.event==MSGDIALOG_HOST_CLOSE && last.by_title==1);
    CHECK(cellMsgDialogAbort()==CELL_OK);
    CHECK(events==2);

    /* Yes/no: answered YES as before; the title's Close of it says NOT_OPENED as before, and closes it for the port. */
    CHECK(cellMsgDialogOpen2(CELL_MSGDIALOG_TYPE_SE_TYPE_NORMAL|CELL_MSGDIALOG_TYPE_BUTTON_TYPE_YESNO,
        (void*)0x300,(void*)0x100,(void*)0x1234,NULL)==CELL_OK);
    CHECK(events==3 && last.event==MSGDIALOG_HOST_OPEN && last.answered==CELL_MSGDIALOG_BUTTON_YES);
    cellSysutilCheckCallback();
    CHECK(calls==2 && last_result==CELL_MSGDIALOG_BUTTON_YES);
    CHECK(cellMsgDialogClose(0)==CELL_MSGDIALOG_ERROR_DIALOG_NOT_OPENED);
    CHECK(events==4 && last.event==MSGDIALOG_HOST_CLOSE);

    /* A progress bar waits for the title: its text and value reach the port, then its close. */
    CHECK(cellMsgDialogOpen2(CELL_MSGDIALOG_TYPE_PROGRESSBAR_SINGLE,
        (void*)0x400,(void*)0x100,(void*)0x1234,NULL)==CELL_OK);
    CHECK(events==5 && last.answered==CELL_MSGDIALOG_BUTTON_INVALID && !strcmp(last_text,"Installing"));
    CHECK(cellMsgDialogProgressBarSetMsg(0,(void*)0x500)==CELL_OK);
    CHECK(events==6 && last.event==MSGDIALOG_HOST_PROGRESS && last.bar==0 && !strcmp(last_text,"Half way"));
    CHECK(cellMsgDialogProgressBarInc(0,30)==CELL_OK);
    CHECK(events==7 && last.percent==30 && !strcmp(last_text,"(null)"));
    cellSysutilCheckCallback();
    CHECK(calls==2);
    CHECK(cellMsgDialogClose(0)==CELL_OK);
    CHECK(events==8 && last.event==MSGDIALOG_HOST_CLOSE && last.by_title==1);
    cellSysutilCheckCallback();
    CHECK(calls==3 && last_result==(u64)(int64_t)CELL_MSGDIALOG_BUTTON_NONE);

    /* No listener: nothing told, the answers the same. */
    msgdialog_host_set_listener(NULL,NULL);
    CHECK(cellMsgDialogOpen2(CELL_MSGDIALOG_TYPE_SE_TYPE_ERROR,(void*)0x200,(void*)0x100,(void*)0x1234,NULL)==CELL_OK);
    CHECK(cellMsgDialogAbort()==CELL_OK);
    CHECK(events==8);

    free(vm_base);
    if (failures) return 1;
    puts("The port's listener is told of each dialog, its progress and its close; the title's answers are unchanged");
    return 0;
}
