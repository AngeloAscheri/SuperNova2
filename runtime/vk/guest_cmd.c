// The game's command buffers, render passes and image layouts (guest.c has the rest of its Vulkan). The console's driver
// is lenient where others needn't be, and the game relies on it (found with the validation layer, 2026-12-13):
//
// - It records texture copies, barriers and query resets inside its render passes. Vulkan allows none of them there, and
//   NVIDIA's driver lost the device 42 frames in. The pass is ended around them and begun again at the next draw, with a
//   twin of it that keeps what's been drawn (load operations; every attachment is stored). Twins are compatible with the
//   game's pass, so its pipelines and framebuffers stay usable.
// - Its image layouts don't add up: a pass left an image in one layout and the next expected another. Every image is in
//   VK_IMAGE_LAYOUT_GENERAL here, from its first submission on, and each layout the game names is made that.
// - Its barriers name stages that don't go with their accesses: they get all stages.
#include <SDL3/SDL.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "guest.h"
#include "tape.h"
#include "vk.h"

#define A(type, i) ((type)(uintptr_t)c->x[i])
#define GENERAL VK_IMAGE_LAYOUT_GENERAL

// ================================================================== handle -> data
// What the game's objects are, by handle: command buffers, passes, images, views, framebuffers. Any thread; a handle freed
// and given out again gets its new data.
typedef struct {
    VkRenderPassBeginInfo bi;  // the pass being recorded (its clear values aren't kept: the twin loads)
    bool in_pass, suspended, query;
    float kx, ky;              // the pass's target over the game's (scale.c)
    VkViewport vp;             // as the game set them, and whether the GPU has them (for this pass's scale)
    VkRect2D sc;
    bool vp_set, sc_set, vp_new, sc_new;
    bool movie;                // what's drawn is a movie (tape.h tape_set_movie)
    VkPipeline pipe;           // (debug: hidden)
} CbState;
typedef struct { uint64_t key; void *val; } Slot;
static Slot *slots;
static uint32_t nslots, nused;  // (nslots a power of two; used: with the freed ones, key 1)
static pthread_rwlock_t slots_lock = PTHREAD_RWLOCK_INITIALIZER;
static uint32_t slot_hash(uint64_t key) { return (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 32) & (nslots - 1); }

void *vk_guest_get(uint64_t key) {
    void *v = NULL;
    pthread_rwlock_rdlock(&slots_lock);
    if (nslots)
        for (uint32_t h = slot_hash(key); slots[h].key; h = (h + 1) & (nslots - 1))
            if (slots[h].key == key) { v = slots[h].val; break; }
    pthread_rwlock_unlock(&slots_lock);
    return v;
}
static void slot_put(uint64_t key, void *val) {
    uint32_t h = slot_hash(key), grave = UINT32_MAX;
    for (; slots[h].key; h = (h + 1) & (nslots - 1)) {
        if (slots[h].key == key) { slots[h].val = val; return; }
        if (slots[h].key == 1 && grave == UINT32_MAX) grave = h;
    }
    if (grave != UINT32_MAX) h = grave;
    else nused++;
    slots[h] = (Slot){key, val};
}
void vk_guest_put(uint64_t key, void *val) {
    pthread_rwlock_wrlock(&slots_lock);
    if (!nslots || nused * 2 >= nslots) {
        Slot *old = slots;
        uint32_t n = nslots, live = 0;
        for (uint32_t i = 0; i < n; i++) live += old[i].key > 1;
        nslots = 4096;
        while (nslots < live * 4) nslots *= 2;
        slots = calloc(nslots, sizeof *slots);
        if (!slots) FATAL("out of memory\n");
        nused = 0;
        for (uint32_t i = 0; i < n; i++)
            if (old[i].key > 1) slot_put(old[i].key, old[i].val);
        free(old);
    }
    slot_put(key, val);
    pthread_rwlock_unlock(&slots_lock);
}
void *vk_guest_take(uint64_t key) {  // (its data, forgotten here)
    void *v = NULL;
    pthread_rwlock_wrlock(&slots_lock);
    if (nslots)
        for (uint32_t h = slot_hash(key); slots[h].key; h = (h + 1) & (nslots - 1))
            if (slots[h].key == key) { v = slots[h].val; slots[h] = (Slot){1, NULL}; break; }
    pthread_rwlock_unlock(&slots_lock);
    return v;
}
#define lookup vk_guest_get
#define remember vk_guest_put
static CbState *cb_state(VkCommandBuffer cb) {
    CbState *s = lookup((uint64_t)(uintptr_t)cb);
    if (!s) remember((uint64_t)(uintptr_t)cb, s = calloc(1, sizeof *s));
    return s;
}

// ================================================================== one frame, listed
// (debug) LARECOMP_VK_FRAME=<frame>: what the game records for that frame - passes with their targets, viewports, draws,
// copies - in the log, "[frame]" lines
uint64_t renderer_present_count(void);
static bool listing(void) {
    static int64_t at = -2;
    if (at == -2) at = getenv("LARECOMP_VK_FRAME") ? atoll(getenv("LARECOMP_VK_FRAME")) : -1;
    return at >= 0 && renderer_present_count() == (uint64_t)at;
}
// (debug) LARECOMP_VK_HIDE=<frame>:<n>: from that frame on each one leaves out the next n draws (below 0: draws n more
// and those from <end> on: <frame>:-<n>:<end>), which the log names ("[hide]"): with LARECOMP_SHOT_AT, what draws what
static bool hidden(VkPipeline pipe, uint32_t count) {
    static int64_t at = -2, per, end = 1 << 30;
    static uint64_t frame;
    static uint32_t no;
    if (at == -2) {
        long long a = -1, n = 0;
        const char *e = getenv("LARECOMP_VK_HIDE");
        long long z = 1 << 30;
        if (!e || sscanf(e, "%lld:%lld:%lld", &a, &n, &z) < 2) a = -1;
        per = n, end = z, at = a;
    }
    if (at < 0) return false;
    uint64_t f = renderer_present_count();
    if (f != frame) frame = f, no = 0;
    uint32_t k = no++;
    if ((int64_t)f < at || (per < 0 ? (int64_t)k < -per * ((int64_t)f - at) || k >= end : k / per != (int64_t)f - at)) return false;
    LOG("[hide] frame %llu: draw %u, %u vertices, pipeline %llx\n", (unsigned long long)f, k, count, (unsigned long long)(uint64_t)pipe);
    return true;
}
static _Atomic uint32_t list_draws, list_verts;
static void list_flush(void) {
    if (list_draws) LOG("[frame]     %u draws, %u vertices\n", list_draws, list_verts);
    list_draws = list_verts = 0;
}
static const char *img_name(uint64_t h, char *buf, size_t cap) {
    GuestImage *g = vk_guest_get(h);
    if (g) snprintf(buf, cap, "%llx %ux%u f%d%s", (unsigned long long)h & 0xFFFFFF, g->w, g->h, g->format, g->linear ? " linear" : "");
    else snprintf(buf, cap, "%llx ?", (unsigned long long)h & 0xFFFFFF);
    return buf;
}

// ================================================================== render passes
static _Atomic uint64_t n_splits, n_passes;
void vk_guest_cmd_stats(uint64_t *passes, uint64_t *splits) { *passes = n_passes, *splits = n_splits; }

GUEST_VK("vkCreateRenderPass", g_vkCreateRenderPass) {
    VkRenderPassCreateInfo ci = *A(const VkRenderPassCreateInfo *, 1);
    VkAttachmentDescription at[8];
    VkSubpassDescription sp[4];
    VkAttachmentReference ref[64];
    uint32_t nref = 0;
    if (ci.attachmentCount > 8 || ci.subpassCount > 4) FATAL("a render pass with %u attachments, %u subpasses\n", ci.attachmentCount, ci.subpassCount);
    for (uint32_t i = 0; i < ci.attachmentCount; i++) {
        at[i] = ci.pAttachments[i];
        at[i].format = vk_guest_format(at[i].format);
        at[i].initialLayout = at[i].finalLayout = GENERAL;
        at[i].storeOp = at[i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;  // (a split pass goes on from it)
    }
    for (uint32_t i = 0; i < ci.subpassCount; i++) {
        sp[i] = ci.pSubpasses[i];
#define REFS(field, count)                                                                        \
        if (sp[i].field) {                                                                        \
            if (nref + (count) > 64) FATAL("a render pass with too many attachment references\n"); \
            memcpy(ref + nref, sp[i].field, (count) * sizeof *ref);                               \
            for (uint32_t k = 0; k < (count); k++) ref[nref + k].layout = GENERAL;                \
            sp[i].field = ref + nref;                                                             \
            nref += (count);                                                                      \
        }
        REFS(pInputAttachments, sp[i].inputAttachmentCount)
        REFS(pColorAttachments, sp[i].colorAttachmentCount)
        REFS(pResolveAttachments, sp[i].colorAttachmentCount)
        REFS(pDepthStencilAttachment, 1)
#undef REFS
    }
    ci.pAttachments = at;
    ci.pSubpasses = sp;
    VkResult r = vkCreateRenderPass(g_vk.dev, &ci, NULL, A(VkRenderPass *, 3));
    if (r == VK_SUCCESS) {
        VkRenderPass twin = VK_NULL_HANDLE;
        for (uint32_t i = 0; i < ci.attachmentCount; i++) at[i].loadOp = at[i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        if (ci.subpassCount == 1) r = vkCreateRenderPass(g_vk.dev, &ci, NULL, &twin);
        remember((uint64_t)*A(VkRenderPass *, 3), (void *)twin);
    }
    c->x[0] = (uint32_t)r;
}
GUEST_VK("vkDestroyRenderPass", g_vkDestroyRenderPass) {
    VkRenderPass rp = A(VkRenderPass, 1);
    if (!rp) return;
    VkRenderPass twin = (VkRenderPass)lookup((uint64_t)rp);
    if (twin) vkDestroyRenderPass(g_vk.dev, twin, NULL);
    vkDestroyRenderPass(g_vk.dev, rp, NULL);
}

void vk_full_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                         .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0, NULL, 0, NULL);
}

// Before a command a pass can't hold
static void outside(VkCommandBuffer cb) {
    CbState *s = cb_state(cb);
    if (!s->in_pass || s->suspended) return;
    if (s->query) {
        static _Atomic int once;
        if (!once++) LOG("[gvk] a pass split while it counts samples: the count is off\n");
    }
    vkCmdEndRenderPass(cb);
    vk_full_barrier(cb);
    s->suspended = true;
    n_splits++;
}
// Before one that only goes inside
static void inside(VkCommandBuffer cb) {
    CbState *s = cb_state(cb);
    if (!s->suspended) return;
    vk_full_barrier(cb);
    VkRenderPass twin = (VkRenderPass)lookup((uint64_t)s->bi.renderPass);
    if (!twin) FATAL("a render pass with several subpasses was split\n");
    VkRenderPassBeginInfo bi = s->bi;  // (its framebuffer and area: scaled already)
    bi.renderPass = twin;
    vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
    s->suspended = false;
}

// Viewports and scissors as they come to a draw: the game sets them before and inside its passes, in its own pixels
VkRect2D vk_scaled_rect(VkRect2D r, float kx, float ky) {
    if (kx == 1 && ky == 1) return r;
    float x0 = roundf((float)r.offset.x * kx), y0 = roundf((float)r.offset.y * ky);
    float x1 = roundf((float)(r.offset.x + (int64_t)r.extent.width) * kx), y1 = roundf((float)(r.offset.y + (int64_t)r.extent.height) * ky);
    return (VkRect2D){{(int32_t)x0, (int32_t)y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}};
}
static void before_draw(VkCommandBuffer cb) {
    inside(cb);
    CbState *s = cb_state(cb);
    if (s->vp_new) {
        VkViewport v = s->movie ? tape_movie_view(s->vp) : s->vp;
        v.x *= s->kx, v.width *= s->kx, v.y *= s->ky, v.height *= s->ky;
        vkCmdSetViewport(cb, 0, 1, &v);
        if (s->movie) {
            VkViewport all = {s->vp.x * s->kx, s->vp.y * s->ky, s->vp.width * s->kx, s->vp.height * s->ky, 0, 1};
            tape_movie_sides(cb, all, v);
        }
        s->vp_new = false;
    }
    if (s->sc_new) {
        VkRect2D r = vk_scaled_rect(s->sc, s->kx, s->ky);
        vkCmdSetScissor(cb, 0, 1, &r);
        s->sc_new = false;
    }
}

GUEST_VK("vkBeginCommandBuffer", g_vkBeginCommandBuffer) {
    VkCommandBuffer cb = A(VkCommandBuffer, 0);
    *cb_state(cb) = (CbState){.kx = 1, .ky = 1};
    if (tape_on()) tape_begin(cb);
    c->x[0] = (uint32_t)vkBeginCommandBuffer(cb, A(const VkCommandBufferBeginInfo *, 1));
}
GUEST_VK("vkCmdBeginRenderPass", g_vkCmdBeginRenderPass) {
    VkCommandBuffer cb = A(VkCommandBuffer, 0);
    CbState *s = cb_state(cb);
    const VkRenderPassBeginInfo *bi = A(const VkRenderPassBeginInfo *, 1);
    if (tape_on()) {
        Op *o = tape_op(cb, OP_PASS);
        o->pass.bi = *bi;
        o->pass.bi.pNext = NULL, o->pass.bi.pClearValues = NULL;
        if (o->pass.bi.clearValueCount > 4) o->pass.bi.clearValueCount = 4;
        for (uint32_t i = 0; i < o->pass.bi.clearValueCount; i++) o->pass.clear[i] = bi->pClearValues[i];
    }
    s->bi = *bi;
    s->bi.pNext = NULL, s->bi.clearValueCount = 0, s->bi.pClearValues = NULL;
    s->in_pass = true, s->suspended = false, s->query = false;
    VkRenderPassBeginInfo at = *bi;
    at.framebuffer = vk_scale_framebuffer(bi->framebuffer, &s->kx, &s->ky);
    at.renderArea = vk_scaled_rect(bi->renderArea, s->kx, s->ky);
    s->bi.framebuffer = at.framebuffer, s->bi.renderArea = at.renderArea;
    s->vp_new = s->vp_set, s->sc_new = s->sc_set;
    n_passes++;
    if (listing()) {
        GuestFb *f = vk_guest_get((uint64_t)bi->framebuffer);
        char b1[80] = "", b2[80] = "";
        if (f && f->n > 0 && f->view[0]) img_name((uint64_t)f->view[0]->image, b1, sizeof b1);
        if (f && f->n > 1 && f->view[1]) img_name((uint64_t)f->view[1]->image, b2, sizeof b2);
        list_flush();
        LOG("[frame] pass into %s%s%s, area %d,%d %ux%u, %u clears\n", b1, b2[0] ? " + " : "", b2, bi->renderArea.offset.x, bi->renderArea.offset.y,
            bi->renderArea.extent.width, bi->renderArea.extent.height, bi->clearValueCount);
    }
    vkCmdBeginRenderPass(cb, &at, A(VkSubpassContents, 2));
}
GUEST_VK("vkCmdEndRenderPass", g_vkCmdEndRenderPass) {
    VkCommandBuffer cb = A(VkCommandBuffer, 0);
    CbState *s = cb_state(cb);
    if (tape_on()) tape_op(cb, OP_END);
    if (s->in_pass && !s->suspended) {
        vkCmdEndRenderPass(cb);
        vk_full_barrier(cb);  // (what it drew, read by what comes next: the layouts' transitions used to order them)
    }
    s->in_pass = s->suspended = false;
}
GUEST_VK("vkCmdDraw", g_vkCmdDraw) {
    VkCommandBuffer cb = A(VkCommandBuffer, 0);
    before_draw(cb);
    if (listing()) list_draws++, list_verts += A(uint32_t, 1);
    if (tape_on()) {
        Op *o = tape_op(cb, OP_DRAW);
        o->draw.count = A(uint32_t, 1), o->draw.instances = A(uint32_t, 2), o->draw.first = A(uint32_t, 3), o->draw.first_instance = A(uint32_t, 4), o->draw.base = 0;
    }
    if (!hidden(cb_state(cb)->pipe, A(uint32_t, 1))) vkCmdDraw(cb, A(uint32_t, 1), A(uint32_t, 2), A(uint32_t, 3), A(uint32_t, 4));
}
GUEST_VK("vkCmdDrawIndexed", g_vkCmdDrawIndexed) {
    VkCommandBuffer cb = A(VkCommandBuffer, 0);
    before_draw(cb);
    if (listing()) list_draws++, list_verts += A(uint32_t, 1);
    if (tape_on()) {
        Op *o = tape_op(cb, OP_DRAW_INDEXED);
        o->draw.count = A(uint32_t, 1), o->draw.instances = A(uint32_t, 2), o->draw.first = A(uint32_t, 3), o->draw.base = (int32_t)c->x[4], o->draw.first_instance = A(uint32_t, 5);
    }
    if (!hidden(cb_state(cb)->pipe, A(uint32_t, 1))) vkCmdDrawIndexed(cb, A(uint32_t, 1), A(uint32_t, 2), A(uint32_t, 3), (int32_t)c->x[4], A(uint32_t, 5));
}
GUEST_VK("vkCmdBindPipeline", g_vkCmdBindPipeline) {
    VkCommandBuffer cb = A(VkCommandBuffer, 0);
    if (tape_on()) tape_op(cb, OP_PIPE)->pipe = A(VkPipeline, 2);
    cb_state(cb)->pipe = A(VkPipeline, 2);
    vkCmdBindPipeline(cb, A(VkPipelineBindPoint, 1), A(VkPipeline, 2));
}
GUEST_VK("vkCmdBindDescriptorSets", g_vkCmdBindDescriptorSets) {
    VkCommandBuffer cb = A(VkCommandBuffer, 0);
    uint32_t n = A(uint32_t, 4);
    if (tape_on()) {
        if (n > 4 || A(uint32_t, 6)) FATAL("%u descriptor sets bound at once, %u offsets\n", n, A(uint32_t, 6));
        Op *o = tape_op(cb, OP_SETS);
        o->sets.first = A(uint32_t, 3), o->sets.n = n;
        for (uint32_t i = 0; i < n; i++) o->sets.set[i] = tape_set_copy(cb, A(const VkDescriptorSet *, 5)[i]);
    }
    for (uint32_t i = 0; i < n; i++) {  // (its textures: set 1)
        if (A(uint32_t, 3) + i != 1) continue;
        const GuestSet *g = vk_guest_get((uint64_t)A(const VkDescriptorSet *, 5)[i]);
        CbState *s = cb_state(cb);
        bool movie = g && tape_set_movie(g);
        if (movie != s->movie) s->movie = movie, s->vp_new = s->vp_set;
    }
    vkCmdBindDescriptorSets(cb, A(VkPipelineBindPoint, 1), A(VkPipelineLayout, 2), A(uint32_t, 3), n, A(const VkDescriptorSet *, 5), A(uint32_t, 6),
                            A(const uint32_t *, 7));
}
GUEST_VK("vkCmdBindIndexBuffer", g_vkCmdBindIndexBuffer) {
    VkCommandBuffer cb = A(VkCommandBuffer, 0);
    if (tape_on()) {
        Op *o = tape_op(cb, OP_INDEX);
        o->index.buf = A(VkBuffer, 1), o->index.at = c->x[2], o->index.type = A(VkIndexType, 3);
    }
    vkCmdBindIndexBuffer(cb, A(VkBuffer, 1), c->x[2], A(VkIndexType, 3));
}
GUEST_VK("vkCmdBindVertexBuffers", g_vkCmdBindVertexBuffers) {
    VkCommandBuffer cb = A(VkCommandBuffer, 0);
    uint32_t n = A(uint32_t, 2);
    if (tape_on()) {
        if (n > 8) FATAL("%u vertex buffers bound at once\n", n);
        Op *o = tape_op(cb, OP_VERTS);
        o->verts.first = A(uint32_t, 1), o->verts.n = n;
        for (uint32_t i = 0; i < n; i++) o->verts.buf[i] = A(const VkBuffer *, 3)[i], o->verts.at[i] = A(const VkDeviceSize *, 4)[i];
    }
    vkCmdBindVertexBuffers(cb, A(uint32_t, 1), n, A(const VkBuffer *, 3), A(const VkDeviceSize *, 4));
}
GUEST_VK("vkCmdPushConstants", g_vkCmdPushConstants) {
    VkCommandBuffer cb = A(VkCommandBuffer, 0);
    uint32_t n = A(uint32_t, 4);
    if (tape_on()) {
        if (n > 128) FATAL("%u bytes of push constants\n", n);
        Op *o = tape_op(cb, OP_PUSH);
        o->push.layout = A(VkPipelineLayout, 1), o->push.stages = A(VkShaderStageFlags, 2), o->push.at = A(uint32_t, 3), o->push.n = n;
        memcpy(o->push.data, A(const void *, 5), n);
    }
    vkCmdPushConstants(cb, A(VkPipelineLayout, 1), A(VkShaderStageFlags, 2), A(uint32_t, 3), n, A(const void *, 5));
}

GUEST_VK("vkCmdSetViewport", g_vkCmdSetViewport) {
    const VkViewport *v = A(const VkViewport *, 3);
    if (listing()) {
        static VkViewport was;
        list_flush();
        if (memcmp(&was, v, sizeof was)) LOG("[frame]     viewport %g,%g %gx%g depth %g..%g\n", v->x, v->y, v->width, v->height, v->minDepth, v->maxDepth);
        was = *v;
    }
    if (tape_on()) tape_op(A(VkCommandBuffer, 0), OP_VIEW)->view = *v;
    CbState *s = cb_state(A(VkCommandBuffer, 0));
    s->vp = *v, s->vp_set = s->vp_new = true;
}
GUEST_VK("vkCmdSetScissor", g_vkCmdSetScissor) {
    const VkRect2D *r = A(const VkRect2D *, 3);
    if (listing()) {
        static VkRect2D was;
        if (memcmp(&was, r, sizeof was)) list_flush(), LOG("[frame]     scissor %d,%d %ux%u\n", r->offset.x, r->offset.y, r->extent.width, r->extent.height);
        was = *r;
    }
    if (tape_on()) tape_op(A(VkCommandBuffer, 0), OP_SCISSOR)->scissor = *r;
    CbState *s = cb_state(A(VkCommandBuffer, 0));
    s->sc = *r, s->sc_set = s->sc_new = true;
}

// ================================================================== queries
GUEST_VK("vkCmdBeginQuery", g_vkCmdBeginQuery) {
    VkCommandBuffer cb = A(VkCommandBuffer, 0);
    inside(cb);
    cb_state(cb)->query = cb_state(cb)->in_pass;
    vkCmdBeginQuery(cb, A(VkQueryPool, 1), A(uint32_t, 2), A(uint32_t, 3));
}
GUEST_VK("vkCmdEndQuery", g_vkCmdEndQuery) {
    VkCommandBuffer cb = A(VkCommandBuffer, 0);
    inside(cb);  // (ended in a pass, as it began)
    cb_state(cb)->query = false;
    vkCmdEndQuery(cb, A(VkQueryPool, 1), A(uint32_t, 2));
}
GUEST_VK("vkCmdResetQueryPool", g_vkCmdResetQueryPool) {
    VkCommandBuffer cb = A(VkCommandBuffer, 0);
    outside(cb);
    vkCmdResetQueryPool(cb, A(VkQueryPool, 1), A(uint32_t, 2), A(uint32_t, 3));
}

// ================================================================== copies and barriers
GUEST_VK("vkCmdCopyImage", g_vkCmdCopyImage) {
    VkCommandBuffer cb = A(VkCommandBuffer, 0);
    outside(cb);
    if (listing()) {
        const VkImageCopy *r = A(const VkImageCopy *, 6);
        char b1[80], b2[80];
        list_flush();
        LOG("[frame]   copy %s -> %s, %ux%u at %d,%d -> %d,%d\n", img_name(c->x[1], b1, sizeof b1), img_name(c->x[3], b2, sizeof b2), r->extent.width,
            r->extent.height, r->srcOffset.x, r->srcOffset.y, r->dstOffset.x, r->dstOffset.y);
    }
    if (tape_on()) {
        Op *o = tape_op(cb, OP_COPY);
        o->copy.from = A(VkImage, 1), o->copy.to = A(VkImage, 3), o->copy.r = *A(const VkImageCopy *, 6);
    }
    GuestImage *from = vk_guest_get(c->x[1]), *to = vk_guest_get(c->x[3]);
    if (from && from->linear && to && !to->linear) vk_prompts_upload(from, to, A(const VkImageCopy *, 6)), vk_texpack_upload(from, to, A(const VkImageCopy *, 6));
    vk_scale_copy_from(cb, A(VkImage, 1));
    vkCmdCopyImage(cb, A(VkImage, 1), GENERAL, A(VkImage, 3), GENERAL, A(uint32_t, 5), A(const VkImageCopy *, 6));
    vk_scale_copy_to(cb, A(VkImage, 3));
}
GUEST_VK("vkCmdCopyImageToBuffer", g_vkCmdCopyImageToBuffer) {
    VkCommandBuffer cb = A(VkCommandBuffer, 0);
    if (A(uint32_t, 4) && (A(const VkBufferImageCopy *, 5)->imageSubresource.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        static _Atomic int once;
        // (24-bit values for the game to read: with 32-bit float depth they'd need converting)
        if (!once++) LOG("[gvk] the game reads its depth buffer back%s\n",
                         vk_guest_format(VK_FORMAT_D24_UNORM_S8_UINT) == VK_FORMAT_D24_UNORM_S8_UINT ? "" : ": in the wrong format on this GPU");
    }
    outside(cb);
    if (listing()) {
        const VkBufferImageCopy *r = A(const VkBufferImageCopy *, 5);
        char b1[80];
        list_flush();
        LOG("[frame]   read back %s, %ux%u at %d,%d\n", img_name(c->x[1], b1, sizeof b1), r->imageExtent.width, r->imageExtent.height, r->imageOffset.x, r->imageOffset.y);
    }
    vk_scale_copy_from(cb, A(VkImage, 1));
    vkCmdCopyImageToBuffer(cb, A(VkImage, 1), GENERAL, A(VkBuffer, 3), A(uint32_t, 4), A(const VkBufferImageCopy *, 5));
}

// (ten arguments: the last two on the stack, eight bytes each)
GUEST_VK("vkCmdPipelineBarrier", g_vkCmdPipelineBarrier) {
    const uint64_t *st = (const uint64_t *)(uintptr_t)c->sp;
    VkCommandBuffer cb = A(VkCommandBuffer, 0);
    uint32_t n = (uint32_t)st[0];
    const VkImageMemoryBarrier *im = (const VkImageMemoryBarrier *)(uintptr_t)st[1];
    VkImageMemoryBarrier b[32];
    outside(cb);
    VkPipelineStageFlags src = A(uint32_t, 1) | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, dst = A(uint32_t, 2) | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    if (tape_on()) tape_op(cb, OP_BARRIER);
    uint32_t done = 0;
    do {
        uint32_t k = n - done < 32 ? n - done : 32;
        for (uint32_t i = 0; i < k; i++) {
            b[i] = im[done + i];
            // (all images are in one layout: what's left of the barrier is its accesses. A staging image the game has
            // filled goes from PREINITIALIZED, which keeps what was written)
            b[i].oldLayout = b[i].oldLayout == VK_IMAGE_LAYOUT_PREINITIALIZED ? b[i].oldLayout : GENERAL;
            b[i].newLayout = GENERAL;
            b[i].srcQueueFamilyIndex = b[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        }
        vkCmdPipelineBarrier(cb, src, dst, A(uint32_t, 3), done ? 0 : A(uint32_t, 4), A(const VkMemoryBarrier *, 5), done ? 0 : A(uint32_t, 6),
                             A(const VkBufferMemoryBarrier *, 7), k, b);
        done += k;
    } while (done < n);
}

// The game makes most sets as a copy of the one before, thousands a frame in places. A driver may keep them in the GPU's own
// memory (RADV does), which the CPU reads very slowly: copying was up to 90% of the graphics thread's time. So a copy is
// written anew from what's remembered of its source (tape.c). (test) LARECOMP_SET_COPIES=1: the driver's copies, as before
static void copy_sets(uint32_t n, const VkCopyDescriptorSet *cp) {
    enum { ROOM = 512 };
    static __thread VkWriteDescriptorSet w[ROOM];
    static __thread VkDescriptorImageInfo img[ROOM];
    static __thread VkDescriptorBufferInfo buf[ROOM];
    static int driver = -1;
    if (driver < 0) driver = getenv("LARECOMP_SET_COPIES") != NULL;
    uint32_t nw = 0, used = 0;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t each = cp[i].descriptorCount;
        if (used + each > ROOM) vkUpdateDescriptorSets(g_vk.dev, nw, w, 0, NULL), nw = used = 0;
        int k = driver ? -1 : tape_copy_writes(&cp[i], w + nw, img + used, buf + used, ROOM - used);
        if (k < 0) {  // (in the game's order: what came before it first)
            if (nw) vkUpdateDescriptorSets(g_vk.dev, nw, w, 0, NULL), nw = used = 0;
            vkUpdateDescriptorSets(g_vk.dev, 0, NULL, 1, &cp[i]);
        } else {
            for (int q = 0; q < k; q++)
                if (w[nw + q].descriptorType <= VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                    for (uint32_t j = 0; j < w[nw + q].descriptorCount; j++) {
                        VkDescriptorImageInfo *ii = (VkDescriptorImageInfo *)&w[nw + q].pImageInfo[j];
                        ii->imageLayout = GENERAL, ii->imageView = vk_scale_view(ii->imageView);
                    }
            nw += (uint32_t)k, used += each;
        }
        tape_set_copied(&cp[i]);
    }
    if (nw) vkUpdateDescriptorSets(g_vk.dev, nw, w, 0, NULL);
}

// Descriptors naming images: in GENERAL
GUEST_VK("vkUpdateDescriptorSets", g_vkUpdateDescriptorSets) {
    uint32_t n = A(uint32_t, 1), ni = 0;
    const VkWriteDescriptorSet *w = A(const VkWriteDescriptorSet *, 2);
    if (listing()) {
        static _Atomic int nu;
        LOG("[frame] update %d: %u writes, first set %llx binding %u type %d count %u\n", ++nu, n, n ? (unsigned long long)w[0].dstSet & 0xFFFFFF : 0, n ? w[0].dstBinding : 0, n ? w[0].descriptorType : 0, n ? w[0].descriptorCount : 0);
    }
    static __thread VkWriteDescriptorSet *wb;
    static __thread VkDescriptorImageInfo *ib;
    static __thread uint32_t wcap, icap;
#define HAS_IMAGES(t) ((t) == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || (t) == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || \
                       (t) == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || (t) == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT)
    for (uint32_t i = 0; i < n; i++) tape_set_write(&w[i]);  // (always: a set is a copy of one before it)
    for (uint32_t i = 0; i < n; i++) {
        if (HAS_IMAGES(w[i].descriptorType)) ni += w[i].descriptorCount;
    }
    if (n > wcap) wb = realloc(wb, (wcap = n + 64) * sizeof *wb);
    if (ni > icap) ib = realloc(ib, (icap = ni + 64) * sizeof *ib);
    if ((n && !wb) || (ni && !ib)) FATAL("out of memory\n");
    ni = 0;
    for (uint32_t i = 0; i < n; i++) {
        wb[i] = w[i];
        if (!HAS_IMAGES(w[i].descriptorType)) continue;
        for (uint32_t k = 0; k < w[i].descriptorCount; k++) {
            ib[ni + k] = w[i].pImageInfo[k];
            ib[ni + k].imageLayout = GENERAL;
            if (ib[ni + k].imageView) ib[ni + k].imageView = vk_scale_view(ib[ni + k].imageView);
        }
        wb[i].pImageInfo = ib + ni;
        ni += w[i].descriptorCount;
    }
    if (n) vkUpdateDescriptorSets(g_vk.dev, n, wb, 0, NULL);
    copy_sets(A(uint32_t, 3), A(const VkCopyDescriptorSet *, 4));
}

// ================================================================== images into GENERAL before their first use
// Each image bound to its memory waits here for the next submission, which a command buffer of ours with their
// transitions goes ahead of. (Linear ones the game fills itself are moved by its own barriers.)
typedef struct { VkImage img; VkImageAspectFlags aspect; } NewImage;
static NewImage *fresh;
static uint32_t nfresh, fresh_cap;
static pthread_mutex_t fresh_lock = PTHREAD_MUTEX_INITIALIZER;

static VkImageAspectFlags aspect_of(VkFormat f) {
    switch (f) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D32_SFLOAT: return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VK_FORMAT_D16_UNORM_S8_UINT: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    case VK_FORMAT_S8_UINT: return VK_IMAGE_ASPECT_STENCIL_BIT;
    default: return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

// Images waiting for their memory, by handle (made and bound by any thread)
typedef struct { VkImage img; VkFormat format; } Made;
static Made *made;
static uint32_t nmade, made_cap;

void vk_guest_image_made(VkImage img, VkFormat format) {
    pthread_mutex_lock(&fresh_lock);
    if (nmade == made_cap) made = realloc(made, (made_cap = made_cap ? made_cap * 2 : 256) * sizeof *made);
    if (!made) FATAL("out of memory\n");
    made[nmade++] = (Made){img, format};
    pthread_mutex_unlock(&fresh_lock);
}
void vk_guest_image_bound(VkImage img) {
    pthread_mutex_lock(&fresh_lock);
    for (uint32_t i = nmade; i-- > 0;) {
        if (made[i].img != img) continue;
        if (nfresh == fresh_cap) fresh = realloc(fresh, (fresh_cap = fresh_cap ? fresh_cap * 2 : 256) * sizeof *fresh);
        if (!fresh) FATAL("out of memory\n");
        fresh[nfresh++] = (NewImage){img, aspect_of(made[i].format)};
        made[i] = made[--nmade];
        break;
    }
    pthread_mutex_unlock(&fresh_lock);
}
void vk_guest_image_gone(VkImage img) {
    pthread_mutex_lock(&fresh_lock);
    for (uint32_t i = nmade; i-- > 0;)
        if (made[i].img == img) { made[i] = made[--nmade]; break; }
    for (uint32_t i = nfresh; i-- > 0;)
        if (fresh[i].img == img) { fresh[i] = fresh[--nfresh]; break; }
    pthread_mutex_unlock(&fresh_lock);
}

#define RING 16
static struct { VkCommandBuffer cb; VkFence fence; bool busy; } ring[RING];
static VkCommandPool ring_pool;
static int ring_at;

// (the queue locked)
void vk_guest_images_ready(void) {
    pthread_mutex_lock(&fresh_lock);
    if (nfresh) {
        if (!ring_pool) {
            VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                          .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_vk.qfam};
            VK_CHECK(vkCreateCommandPool(g_vk.dev, &pi, NULL, &ring_pool));
        }
        ring_at = (ring_at + 1) % RING;
        VkCommandBuffer *cb = &ring[ring_at].cb;
        if (!*cb) {
            VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = ring_pool,
                                              .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
            VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, cb));
            VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            VK_CHECK(vkCreateFence(g_vk.dev, &fi, NULL, &ring[ring_at].fence));
        }
        if (ring[ring_at].busy) {
            VK_CHECK(vkWaitForFences(g_vk.dev, 1, &ring[ring_at].fence, VK_TRUE, UINT64_MAX));
            vkResetFences(g_vk.dev, 1, &ring[ring_at].fence);
        }
        VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VK_CHECK(vkBeginCommandBuffer(*cb, &bi));
        VkImageMemoryBarrier b[64];
        for (uint32_t done = 0; done < nfresh;) {
            uint32_t k = nfresh - done < 64 ? nfresh - done : 64;
            for (uint32_t i = 0; i < k; i++)
                b[i] = (VkImageMemoryBarrier){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                                              .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                                              .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = GENERAL,
                                              .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                              .image = fresh[done + i].img,
                                              .subresourceRange = {fresh[done + i].aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
            vkCmdPipelineBarrier(*cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, k, b);
            done += k;
        }
        VK_CHECK(vkEndCommandBuffer(*cb));
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = cb};
        VK_CHECK(vkQueueSubmit(g_vk.queue, 1, &si, ring[ring_at].fence));
        ring[ring_at].busy = true;
        nfresh = 0;
    }
    pthread_mutex_unlock(&fresh_lock);
}
