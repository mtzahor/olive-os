#pragma once

#include "blk.h"

u32  gpt_crc32(const u8 *data, usize len);
i64  gpt_read_layout(BlkDevice *dev, OliveDiskLayout *out);
i64  gpt_create_partition(BlkDevice *dev, const OlivePartCreateReq *req);
i64  gpt_delete_partition(BlkDevice *dev, u32 part_idx);
i64  gpt_format_partition(BlkDevice *dev, const OlivePartFormatReq *req);
i64  gpt_init_blank_disk(BlkDevice *dev, const OliveInitGptReq *req);
bool gpt_selftest(void);
