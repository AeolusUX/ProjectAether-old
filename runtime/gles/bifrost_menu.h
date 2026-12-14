/* the settings menu over the paused game: rt_host.c fills it in, the window's thread (gl_proxy.c) draws it */
#pragma once
#define MENU_ROWS 12
typedef struct {
    int open, rows, sel;
    char title[32], hint[80], battery[24], clock[8];
    struct { char label[40], value[20]; } row[MENU_ROWS];
} BifrostMenu;
/* shows this menu (or none) over the last picture at once; 0: there is no window thread to draw it */
int bifrost_menu_show(const BifrostMenu *m);
/* the frame rate display; set from BIFROST_OSD or settings.txt */
extern volatile int bifrost_osd_on;
/* the window: a smooth picture, the whole screen filled (gl_proxy.c); the game's floor shadows (rt_gesoft) */
extern volatile int bifrost_smooth, bifrost_full, bifrost_shadows;
/* set when the game stood still for a while: the frame rate and the log of slow frames start afresh */
extern volatile int bifrost_was_paused;
