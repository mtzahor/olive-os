#pragma once

#include <olive/types.h>

typedef struct {
    u32 addr;
    u32 data;
} Rtw89Reg2;

extern const Rtw89Reg2 rtw8851b_phy_bb_regs[];
extern const u32       rtw8851b_phy_bb_regs_len;
extern const Rtw89Reg2 rtw8851b_phy_radioa_regs[];
extern const u32       rtw8851b_phy_radioa_regs_len;
extern const Rtw89Reg2 rtw8851b_phy_nctl_regs[];
extern const u32       rtw8851b_phy_nctl_regs_len;
