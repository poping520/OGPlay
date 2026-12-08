#ifndef OGPLAY_GZ_IO_H
#define OGPLAY_GZ_IO_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct ogplay_z_gz_io {
    void *opaque;
    int (*open_file)(void *, const char *, int, unsigned);
    int (*read_file)(void *, int, void *, unsigned);
    int (*write_file)(void *, int, const void *, unsigned);
    int64_t (*seek_file)(void *, int, int64_t, int);
    int (*close_file)(void *, int);
    const char *(*error_message)(void *);
} ogplay_z_gz_io;
const ogplay_z_gz_io *ogplay_z_gz_current_io(void);
const ogplay_z_gz_io *ogplay_z_gz_set_io(const ogplay_z_gz_io *);
#ifdef __cplusplus
}
#endif
#endif
