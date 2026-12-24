// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Shared by the plain ABI classifier and the ObjC and libSystem entry points.
// No Block fields other than the class word are read before classification.
struct mine_block_info {
  unsigned long reserved;
  unsigned long size;
  const char *signature;
  const char *layout;
  const void *orig_desc;
  unsigned flags;
};
extern int mine_plain_block_info(const void *, struct mine_block_info *);
extern void *mine_copy_block(const void *);
