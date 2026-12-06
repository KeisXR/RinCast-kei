/* RinCast shim: the RNNoise 0.2 release tarball references "os_support.h" from
   vec.h (generic C path) and vec_neon.h (ARM NEON path) but does not ship it.
   Only OPUS_CLEAR / OPUS_COPY / OPUS_MOVE are needed; map them onto the
   RNN_* helpers from common.h so no Opus headers are required. */
#ifndef RNNOISE_OS_SUPPORT_H
#define RNNOISE_OS_SUPPORT_H

#include "common.h"

#ifndef OPUS_CLEAR
#define OPUS_CLEAR(dst, n) RNN_CLEAR(dst, n)
#endif
#ifndef OPUS_COPY
#define OPUS_COPY(dst, src, n) RNN_COPY(dst, src, n)
#endif
#ifndef OPUS_MOVE
#define OPUS_MOVE(dst, src, n) RNN_MOVE(dst, src, n)
#endif

#endif
