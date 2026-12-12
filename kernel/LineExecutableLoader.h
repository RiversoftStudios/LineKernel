/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: Copyright (C) 2026 Riversoft Studios */

#ifndef __LINEEXECUTABLELOADER_H__
#define __LINEEXECUTABLELOADER_H__

#ifdef CONFIG_ELF
void load_elf_from_filename(const char* filename);
#endif

#endif
