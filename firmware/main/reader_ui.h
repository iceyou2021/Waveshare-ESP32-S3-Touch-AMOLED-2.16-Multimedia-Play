#pragma once
#include <stdbool.h>

// Plain-text reader: picks a .txt from the card, paginates it by screen and
// remembers where the reader stopped.
void reader_ui_open(void);
void reader_ui_open_file(const char *path);
void reader_ui_close(void);
bool reader_ui_active(void);
