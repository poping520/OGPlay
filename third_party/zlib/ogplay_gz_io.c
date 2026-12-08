/* OGPlay: select the guest VFS callbacks used when opening a gzFile. */
#include "gzguts.h"
#if defined(_MSC_VER)
#define OGPLAY_GZ_TLS __declspec(thread)
#else
#define OGPLAY_GZ_TLS _Thread_local
#endif
static OGPLAY_GZ_TLS const ogplay_z_gz_io *ogplay_io;
const ogplay_z_gz_io *ogplay_z_gz_current_io(void) { return ogplay_io; }
const ogplay_z_gz_io *ogplay_z_gz_set_io(const ogplay_z_gz_io *next) {
    const ogplay_z_gz_io *previous = ogplay_io;
    ogplay_io = next;
    return previous;
}

/* Use the original gz allocation-failure path for the bounded guest error arena. */
void ogplay_z_gz_memory_error(gzFile file) { gz_error((gz_statep)file, Z_MEM_ERROR, NULL); }
