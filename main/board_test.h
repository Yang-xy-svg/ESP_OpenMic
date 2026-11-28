#pragma once
/* Hardware diagnostics. SD I/O runs in the card detection/mount task. */
const char *recorder_sd_test(int start);
unsigned recorder_mic_levels(void);
