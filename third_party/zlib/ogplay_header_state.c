#include "deflate.h"
#include "inftrees.h"
#include "inflate.h"
#include "ogplay_zlib.h"

int ogplay_z_inflate_header_active(const z_stream* stream) {
    const struct inflate_state* state = (const struct inflate_state*)stream->state;
    return state && state->head && state->mode <= HCRC;
}

int ogplay_z_deflate_header_active(const z_stream* stream) {
    const deflate_state* state = stream->state;
    return state && state->gzhead && state->wrap == 2 &&
           (state->status == INIT_STATE || state->status == EXTRA_STATE || state->status == NAME_STATE ||
            state->status == COMMENT_STATE || state->status == HCRC_STATE);
}
