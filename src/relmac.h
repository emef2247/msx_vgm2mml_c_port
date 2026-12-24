/*
 * relmac.h - the current (non-v110) mml_macros.compress_macros()
 * pipeline used by blueprint rendering: mml_relative_state
 * normalize() + mml_macro_phrases.prepare() + macro selection +
 * compact_callers(), with the signature() equality check.
 */
#ifndef VGM2MML_RELMAC_H
#define VGM2MML_RELMAC_H

/* compress_macros() current path; NULL on error (the Python stage
 * raises AssertionError/ValueError). */
char *rel_compress_macros(const char *text);

#endif /* VGM2MML_RELMAC_H */
