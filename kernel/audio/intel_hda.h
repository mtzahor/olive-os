#pragma once

#include <olive/types.h>
#include <olive/audio.h>

void intel_hda_init(void);
void intel_hda_start_thread(void);
void intel_hda_suspend(void);
void intel_hda_resume(void);
bool intel_hda_present(void);
void intel_hda_get_info(OliveAudioInfo *out);
i64  intel_hda_ctl(u32 op, u64 arg1, u64 arg2, const u8 *pcm_buf, usize pcm_len);
u32  intel_hda_status_text(char *buf, usize max_len);
bool intel_hda_selftest(void);
