#pragma once

#include <olive/types.h>
#include <olive/bootinfo.h>

/* Pure-integer Stage-1 kernel boot splash showing a growing olive tree
 * directly on the GOP linear framebuffer while Ring 0 subsystems boot.
 * Serial & klog continue logging undisturbed. */
void bootsplash_init(const OliveFramebuffer *fb);
void bootsplash_stage(u32 stage); /* 0..5 progressive growth */
