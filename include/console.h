#ifndef CONSOLE_H
#define CONSOLE_H

#include "common.h"

VOID log_info(CONST CHAR16 *fmt, ...);
VOID log_error(CONST CHAR16 *fmt, ...);
VOID log_screen_quiet(VOID);
// Draw the log on the framebuffer on Apple firmware or with fbcon=1 in boot-args.txt.
VOID console_fb_init(AppContext *ctx);
VOID console_fb_stop(VOID);

#endif