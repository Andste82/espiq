/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md) */
#include "frame_out.h"

#include "espiq/frame.h"
#include "espiq/platform.h"
#include "espiq/proto.h"

/* In front of the payload: the link to the next queued frame, then the frame header. BLOC rounds to 8 bytes. */
#define HEADROOM      ESPIQ_FO_HEADROOM
#define ELEMENT(n)    (HEADROOM + (n) + ESPIQ_PCRC_LEN)

/* The host has at most one command outstanding (PROTOCOL.md): one buffer to write, two for repeated answers. */
#define RSP_FRAMES    3u
/* Reports and LOG have buffers of their own, so waiting DATA cannot take them. More than these only wait in a long pause
 * of the host; then they use the spill memory like DATA. */
#define INFO_FRAMES   10u
#define INFO_PAYLOAD  88u      /* LOG */

typedef struct { bloc_handle_t head, tail; } list_t;

static ESPIQ_COLD BLOC_POOL_STORAGE(rsp_storage, RSP_FRAMES, ELEMENT(ESPIQ_MIN_PAYLOAD));
static ESPIQ_COLD BLOC_POOL_STORAGE(info_storage, INFO_FRAMES, ELEMENT(INFO_PAYLOAD));
static bloc_pool_t rsp_pool, info_pool, fast_pool, spill_pool;
static void *fast_mem, *spill_mem;
static size_t fast_bytes, spill_bytes;
static uint32_t data_payload;
static list_t rsp_list, stream_list;
static uint32_t waiting;

/* The block's first bytes: the header takes the 8 behind them, so they are free while the frame waits. */
static inline bloc_handle_t *link_of(bloc_handle_t b)
{
    return (bloc_handle_t *)(void *)((uint8_t *)bloc_data(b) - bloc_headroom(b));
}

static bool cut(bloc_pool_t *pool, void *mem, size_t size, uint32_t payload)
{
    if (pool->storage && bloc_pool_deinit(pool) != BLOC_OK) return false;
    size_t n = size / BLOC_BLOCK_STRIDE(ELEMENT(payload));
    if (n > BLOC_COUNT_MAX) n = BLOC_COUNT_MAX;
    return n && bloc_pool_init(pool, mem, size, (bloc_count_t)n, (bloc_size_t)ELEMENT(payload)) == BLOC_OK;
}

bool espiq_fo_carve(uint32_t payload)
{
    espiq_fo_flush();
    if (!payload || payload > ESPIQ_FO_MAX_PAYLOAD) return false;
    data_payload = payload;
    return cut(&fast_pool, fast_mem, fast_bytes, payload) &&
           (!spill_mem || cut(&spill_pool, spill_mem, spill_bytes, payload));
}

bool espiq_fo_init(void *fast, size_t fast_size, void *spill, size_t spill_size, uint32_t payload)
{
    fast_mem = fast;
    fast_bytes = fast_size;
    spill_mem = spill;
    spill_bytes = spill_size;
    return bloc_pool_init(&rsp_pool, rsp_storage, sizeof rsp_storage, RSP_FRAMES, ELEMENT(ESPIQ_MIN_PAYLOAD)) == BLOC_OK
        && bloc_pool_init(&info_pool, info_storage, sizeof info_storage, INFO_FRAMES, ELEMENT(INFO_PAYLOAD)) == BLOC_OK
        && espiq_fo_carve(payload);
}

static bool is_fast(bloc_handle_t b)
{
    return (uint8_t *)b >= (uint8_t *)fast_mem && (uint8_t *)b < (uint8_t *)fast_mem + fast_bytes;
}

/* The host has paused so long that all memory waits for it. A report is worth more than old samples: the end of a
 * stream is reported only once. So it takes the place of the oldest frame in the fast memory; the next index shows the
 * gap. */
static bloc_handle_t replace_oldest(void)
{
    bloc_handle_t before = NULL, b = stream_list.head;
    while (b && !is_fast(b)) {
        before = b;
        b = *link_of(b);
    }
    if (!b) return NULL;
    if (before) *link_of(before) = *link_of(b);
    else stream_list.head = *link_of(b);
    if (stream_list.tail == b) stream_list.tail = before;
    waiting -= bloc_len(b);
    bloc_release(b);
    return bloc_alloc(&fast_pool, HEADROOM);
}

bloc_handle_t ESPIQ_HOT espiq_fo_alloc(uint8_t kind, size_t *cap)
{
    bloc_handle_t b;
    if (kind == ESPIQ_KIND_RSP) {
        b = bloc_alloc(&rsp_pool, HEADROOM);
    } else {
        const bool data = kind == ESPIQ_KIND_DATA;
        b = bloc_alloc(data ? &fast_pool : &info_pool, HEADROOM);
        if (!b && spill_mem && (data || data_payload >= INFO_PAYLOAD)) {
            b = bloc_alloc(&spill_pool, HEADROOM);
            if (!b && !data) b = replace_oldest();
        }
    }
    if (b) *cap = bloc_tailroom(b) - ESPIQ_PCRC_LEN;
    return b;
}

bool espiq_fo_complete(bloc_handle_t b, uint8_t kind, uint8_t sid, uint32_t aux, uint16_t len, bool pcrc)
{
    if (bloc_set_len(b, (bloc_size_t)(len + ESPIQ_PCRC_LEN)) != BLOC_OK || bloc_add_header(b, ESPIQ_HDR_LEN) != BLOC_OK)
        return false;
    /* without a CRC the frame is shorter than the room claimed for it */
    return bloc_set_len(b, (bloc_size_t)espiq_frame_finish(bloc_data(b), kind, sid, aux, len, pcrc)) == BLOC_OK;
}

void ESPIQ_HOT espiq_fo_put(uint8_t kind, bloc_handle_t b)
{
    list_t *l = kind == ESPIQ_KIND_RSP ? &rsp_list : &stream_list;
    *link_of(b) = NULL;
    if (l->head) *link_of(l->tail) = b;
    else l->head = b;
    l->tail = b;
    waiting += bloc_len(b);
}

bloc_handle_t ESPIQ_HOT espiq_fo_next(void)
{
    list_t *l = rsp_list.head ? &rsp_list : &stream_list;
    bloc_handle_t b = l->head;
    if (b) {
        l->head = *link_of(b);
        waiting -= bloc_len(b);
    }
    return b;
}

uint32_t ESPIQ_HOT espiq_fo_waiting(void) { return waiting; }

void espiq_fo_flush(void)
{
    for (bloc_handle_t b; (b = espiq_fo_next());) bloc_release(b);
}
