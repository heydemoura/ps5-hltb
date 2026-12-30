/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
int hltb_mystats_export(char *why, size_t cap);
int hltb_mytrophies_export(char *why, size_t cap);
#ifdef __cplusplus
}
#endif
