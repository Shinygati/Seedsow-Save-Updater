#pragma once
#include <stddef.h>

enum {
    GUI_STEP_PROFILES,  /* find existing saves / check SD card  */
    GUI_STEP_COMMIT,    /* fetch latest commit / release info   */
    GUI_STEP_DOWNLOAD,  /* download files                       */
    GUI_STEP_UNUSED3,
    GUI_STEP_UNUSED4,
    GUI_STEP_INSTALL,   /* write + commit                       */
    GUI_STEP_COUNT
};

typedef enum { GUI_PENDING, GUI_ACTIVE, GUI_DONE, GUI_FAILED } GuiStepState;

typedef struct { char name[64]; int full; } GuiProfile;

int  gui_init(void);
void gui_close(void);

/* Override all step label strings before starting a flow. names[GUI_STEP_COUNT]. */
void gui_set_steps(const char *const names[GUI_STEP_COUNT]);

/* Main menu: returns 0=update save, 1=update kaiHEN, -1=cancelled. */
int  gui_menu(void);

/* Yes/No prompt: returns 1=yes, 0=no, -1=back to main menu. */
int  gui_ask(const char *question, const char *detail, const char *yes_label, const char *no_label);
int gui_poll_cancel(void);
int gui_cancelled(void);

void gui_step(int step, GuiStepState state, const char *detail);
void gui_download(size_t now, size_t total);
int  gui_choose(const GuiProfile *profiles, int count);
void gui_result(int ok, const char *heading, const char *detail);
