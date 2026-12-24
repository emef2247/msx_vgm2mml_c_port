/*
 * natopna.h - Port of py/native_imports/opna.py (milestone 9):
 * YM2608 register-state reconstruction, state/segment/unmodeled
 * CSV dumps, and the interpretation issues list.
 */
#ifndef VGM2MML_NATOPNA_H
#define VGM2MML_NATOPNA_H

#include <stddef.h>
#include <stdint.h>

#include "jsonw.h"
#include "natopm.h"   /* FmRow */

/* Returns 0 on success (issues appended to `issues` as a JVal
 * array of strings, sorted); -1 with *err set on analysis error. */
int natopna_dump(const FmRow *rows, size_t n_rows,
                 uint64_t end_vgmticks, const char *states_path,
                 const char *segments_path, const char *unmodeled_path,
                 JVal *issues, char **err);

int natopna_register_channel(int reg, int data, int port);

#endif /* VGM2MML_NATOPNA_H */
