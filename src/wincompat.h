/*
 * wincompat.h - Windows compatibility shims for the MinGW build.
 *
 * Force-included (gcc -include) only by the Makefile's Windows build;
 * every definition is guarded by _WIN32, and POSIX builds never see
 * this file. The C sources use a few POSIX spellings that Windows
 * lacks:
 *
 *   mkdir(path, mode)   - Windows mkdir/_mkdir takes no mode argument.
 *   realpath(path, buf) - resolved with _fullpath instead. The fixed
 *     buffers at the call sites are 4096 bytes; a NULL buffer makes
 *     _fullpath malloc the result, like realpath.
 *   qsort_r (GNU form)  - the Windows CRT has no qsort_r. Routed
 *     through plain qsort with the context held in file statics, the
 *     same pattern src/variant_wave.c already uses for its own sort;
 *     the program is single-threaded and no comparator sorts
 *     recursively, so the shared statics are safe here.
 *   lstat / S_ISLNK     - Windows has no symbolic links in this
 *     program's sense: lstat becomes stat (links are followed) and
 *     S_ISLNK is always false, so the "is this path a symlink" check
 *     in src/blueprint.c simply never fires on Windows.
 *
 * The system headers that declare the one-argument mkdir are included
 * before the macro is defined, so their declarations are not expanded
 * by it (their include guards then keep them out for the rest of the
 * translation unit).
 */
#ifndef MSX_WINCOMPAT_H
#define MSX_WINCOMPAT_H

#ifdef _WIN32

#include <direct.h>
#include <io.h>
#include <stdlib.h>
#include <sys/stat.h>

#define mkdir(path, mode) _mkdir(path)

static inline char *msx_win_realpath(const char *path, char *buf)
{
    return _fullpath(buf, path, buf ? 4096 : 0);
}
#define realpath msx_win_realpath

typedef int (*msx_qsort_r_cmp)(const void *, const void *, void *);
static msx_qsort_r_cmp msx_qsort_r_cmp_fn;
static void *msx_qsort_r_ctx;
static int msx_qsort_r_thunk(const void *a, const void *b)
{
    return msx_qsort_r_cmp_fn(a, b, msx_qsort_r_ctx);
}
static inline void msx_qsort_r(void *base, size_t n, size_t size,
                               msx_qsort_r_cmp cmp, void *ctx)
{
    msx_qsort_r_cmp_fn = cmp;
    msx_qsort_r_ctx = ctx;
    qsort(base, n, size, msx_qsort_r_thunk);
}
#define qsort_r msx_qsort_r

#define lstat stat
#define S_ISLNK(mode) (0)

#endif /* _WIN32 */
#endif /* MSX_WINCOMPAT_H */
