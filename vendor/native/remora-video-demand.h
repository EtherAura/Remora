/* Optional upstream records on a direct host video socket (MIRROR_PROTOCOL.md, §2.1).
 * Incremental, including across short reads. No body storage or allocation: both
 * known commands are empty, and future fields and unknown records are skipped. */
#ifndef REMORA_VIDEO_DEMAND_H
#define REMORA_VIDEO_DEMAND_H

#include <stdbool.h>
#include <stdint.h>

struct remora_video_demand {
   uint32_t size;
   uint32_t received;
   uint8_t type;
   bool paused;
};

enum remora_demand_event {
   REMORA_DEMAND_NONE,
   REMORA_DEMAND_PAUSE,
   REMORA_DEMAND_RESUME,
   REMORA_DEMAND_ERROR
};

static inline enum remora_demand_event
remora_demand_byte(struct remora_video_demand *d, uint8_t byte)
{
   if (d->received < 4) {
      d->size = (d->size << 8) | byte;
      if (++d->received == 4 && (!d->size || d->size > (32u << 20)))
         return REMORA_DEMAND_ERROR;
      return REMORA_DEMAND_NONE;
   }
   if (d->received == 4)
      d->type = byte;
   if (++d->received < 4 + d->size)
      return REMORA_DEMAND_NONE;
   d->size = d->received = 0;
   if (d->type == 0x50) {
      d->paused = true;
      return REMORA_DEMAND_PAUSE;
   }
   if (d->type == 0x52) {
      d->paused = false;
      return REMORA_DEMAND_RESUME;
   }
   return REMORA_DEMAND_NONE;
}

#endif
