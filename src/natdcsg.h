/*
 * natdcsg.h - Port of py/native_imports/dcsg.py: SN76489-family
 * command evidence (writes/states/segments CSVs + analysis.json)
 * for the native source diagnostics.
 */
#ifndef VGM2MML_NATDCSG_H
#define VGM2MML_NATDCSG_H

#include <stddef.h>
#include <stdint.h>

#include "jsonw.h"
#include "natdiag.h"

/* Run the DCSG analysis over the diag event list and write
 * <stem>.native.dcsg.{writes,states,segments}.csv and
 * <stem>.native.dcsg.analysis.json under outdir.  Issue objects
 * (if any) are stored into the report `issues` object under
 * "dcsg".  Returns 0 on success; -1 with *err set on error. */
int natdcsg_dump(const uint8_t *raw, const NatDiag *diag,
                 const char *outdir, const char *stem,
                 JVal *issues, char **err);

#endif /* VGM2MML_NATDCSG_H */
