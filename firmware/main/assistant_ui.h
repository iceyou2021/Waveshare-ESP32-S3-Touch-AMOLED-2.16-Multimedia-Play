#pragma once
#include <stdbool.h>
void assistant_ui_open(void);
void assistant_ui_close(void);
void assistant_ui_stop(void);
void assistant_ui_poll(void);
void assistant_ui_check_service(bool test_reply);
void assistant_ui_test_transcript(void);
void assistant_ui_preview_scene(void);
bool assistant_ui_active(void);
