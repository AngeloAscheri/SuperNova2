// What the game draws in a frame, kept as it's recorded: see tape.h.
#include <stdlib.h>
#include <string.h>

#include "tape.h"

const uint8_t *tape_ptr(VkBuffer buf, VkDeviceSize at) {
    GuestBuf *b = buf ? vk_guest_get((uint64_t)buf) : NULL;
    GuestMem *m = b && b->mem ? vk_guest_get((uint64_t)b->mem) : NULL;
    return m && m->ptr && b->at + at >= m->at ? m->ptr + (b->at + at - m->at) : NULL;
}

static bool dumping(void);
bool tape_on(void) { return between_on() || dumping(); }

// Command buffers' tapes, by handle; a frame's, as they were submitted
typedef struct { VkCommandBuffer cb; Tape t; } CbTape;
static CbTape *cbs;
static uint32_t ncbs;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static Tape frame;

static Tape *tape_of(VkCommandBuffer cb) {
    static __thread VkCommandBuffer last;
    static __thread uint32_t at;
    pthread_mutex_lock(&lock);
    if (last != cb || at >= ncbs || cbs[at].cb != cb) {
        for (at = 0; at < ncbs && cbs[at].cb != cb; at++) {}
        if (at == ncbs) {
            cbs = realloc(cbs, (ncbs + 1) * sizeof *cbs);
            if (!cbs) FATAL("out of memory\n");
            cbs[ncbs++] = (CbTape){.cb = cb};
        }
        last = cb;
    }
    Tape *t = &cbs[at].t;
    pthread_mutex_unlock(&lock);
    return t;
}
static Op *op_new(Tape *t) {
    if (t->n == t->cap) t->op = realloc(t->op, (t->cap = t->cap ? t->cap * 2 : 1024) * sizeof *t->op);
    if (!t->op) FATAL("out of memory\n");
    return &t->op[t->n++];
}
Op *tape_op(VkCommandBuffer cb, OpKind kind) {
    Op *o = op_new(tape_of(cb));
    o->kind = kind;
    return o;
}
static uint32_t bytes_new(Tape *t, uint32_t n) {  // (offset 0: none)
    if (!t->used) t->used = 16;
    uint32_t at = t->used;
    if (at + n > t->room) t->bytes = realloc(t->bytes, t->room = (at + n) * 2 + 65536);
    if (!t->bytes) FATAL("out of memory\n");
    t->used = at + ((n + 15) & ~15u);
    return at;
}
bool tape_set_movie(const GuestSet *s) {
    for (int b = 0; b < SET_BINDINGS; b++) {
        if (s->b[b].type != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) continue;
        for (uint32_t i = 0; i < s->b[b].count; i++) {
            const GuestView *v = s->b[b].img[i].imageView ? vk_guest_get((uint64_t)s->b[b].img[i].imageView) : NULL;
            const GuestImage *g = v ? v->img : NULL;
            if (g && g->format == VK_FORMAT_R8_UNORM && g->w >= 1280 && g->w * 9 == g->h * 16) return true;
        }
    }
    return false;
}
VkViewport tape_movie_view(VkViewport v) {
    extern float picture_shape(void);  // runtime/hle/picture.c
    float s = picture_shape(), w = s > 1 ? v.width / s : v.width, h = s < 1 ? v.height * s : v.height;
    v.x += (v.width - w) / 2, v.width = w;
    v.y += (v.height - h) / 2, v.height = h;
    return v;
}
void tape_movie_sides(VkCommandBuffer cb, VkViewport all, VkViewport movie) {
    int32_t x0 = (int32_t)all.x, x1 = (int32_t)(movie.x + 0.5f), x2 = (int32_t)(movie.x + movie.width + 0.5f), x3 = (int32_t)(all.x + all.width + 0.5f);
    int32_t y0 = (int32_t)all.y, y1 = (int32_t)(movie.y + 0.5f), y2 = (int32_t)(movie.y + movie.height + 0.5f), y3 = (int32_t)(all.y + all.height + 0.5f);
    bool beside = x1 > x0 && x3 > x2, above = y1 > y0 && y3 > y2;
    if (!beside && !above) return;
    VkClearAttachment a = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .clearValue.color.float32 = {0, 0, 0, 1}};
    VkClearRect r[2] = {{beside ? (VkRect2D){{x0, y0}, {(uint32_t)(x1 - x0), (uint32_t)(y3 - y0)}} : (VkRect2D){{x0, y0}, {(uint32_t)(x3 - x0), (uint32_t)(y1 - y0)}}, 0, 1},
                        {beside ? (VkRect2D){{x2, y0}, {(uint32_t)(x3 - x2), (uint32_t)(y3 - y0)}} : (VkRect2D){{x0, y2}, {(uint32_t)(x3 - x0), (uint32_t)(y3 - y2)}}, 0, 1}};
    vkCmdClearAttachments(cb, 1, &a, 2, r);
}
uint32_t tape_set_copy(VkCommandBuffer cb, VkDescriptorSet set) {
    const GuestSet *s = set ? vk_guest_get((uint64_t)set) : NULL;
    if (!s || !s->layout) return 0;
    uint32_t n = 0;
    for (int b = 0; b < SET_BINDINGS; b++) n += s->b[b].count;
    Tape *t = tape_of(cb);
    uint32_t at = bytes_new(t, (uint32_t)(sizeof(SetCopy) + n * sizeof(SetEntry)));
    SetCopy *c = (SetCopy *)(t->bytes + at);
    c->layout = s->layout, c->n = n, c->movie = tape_set_movie(s), n = 0;
    for (int b = 0; b < SET_BINDINGS; b++)
        for (uint32_t i = 0; i < s->b[b].count; i++) {
            SetEntry *e = &c->e[n++];
            e->binding = (uint8_t)b, e->at = (uint8_t)i, e->type = (uint8_t)s->b[b].type;
            if (e->type <= VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) e->img = s->b[b].img[i];
            else e->buf = s->b[b].buf[i];
        }
    return at;
}
void tape_begin(VkCommandBuffer cb) { Tape *t = tape_of(cb); t->n = t->used = 0; }
void tape_submit(uint32_t n, const VkSubmitInfo *si) {
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t k = 0; k < si[i].commandBufferCount; k++) {
            Tape *t = tape_of(si[i].pCommandBuffers[k]);
            uint32_t base = t->used ? bytes_new(&frame, t->used) : 0;
            if (t->used) memcpy(frame.bytes + base, t->bytes, t->used);
            for (uint32_t j = 0; j < t->n; j++) {
                Op *o = op_new(&frame);
                *o = t->op[j];
                if (o->kind == OP_SETS) for (uint32_t q = 0; q < o->sets.n; q++) if (o->sets.set[q]) o->sets.set[q] += base;
            }
        }
}

void tape_set_made(VkDescriptorSet set, VkDescriptorSetLayout layout) {
    GuestSet *s = vk_guest_get((uint64_t)set);
    if (!s) vk_guest_put((uint64_t)set, s = malloc(sizeof *s));
    if (!s) FATAL("out of memory\n");
    memset(s, 0, sizeof *s);
    s->layout = layout;
}
void tape_layout_made(VkDescriptorSetLayout layout, const VkDescriptorSetLayoutCreateInfo *ci) {
    GuestSetLayout *l = vk_guest_get((uint64_t)layout);
    if (!l) vk_guest_put((uint64_t)layout, l = malloc(sizeof *l));
    if (!l) FATAL("out of memory\n");
    memset(l, 0, sizeof *l);
    for (uint32_t i = 0; i < ci->bindingCount; i++) {
        const VkDescriptorSetLayoutBinding *b = &ci->pBindings[i];
        if (b->binding < SET_BINDINGS && b->descriptorCount <= SET_COUNT) l->count[b->binding] = b->descriptorCount;
        else LOG("[tape] a descriptor set layout past what's kept (binding %u, %u descriptors)\n", b->binding, b->descriptorCount);
    }
}
// (a write goes on into the next binding where one is full: the game writes its matrices that way)
static bool slot_at(const GuestSetLayout *l, uint32_t *b, uint32_t *at);
void tape_set_write(const VkWriteDescriptorSet *w) {
    GuestSet *s = vk_guest_get((uint64_t)w->dstSet);
    const GuestSetLayout *l = s && s->layout ? vk_guest_get((uint64_t)s->layout) : NULL;
    if (!l) return;
    uint32_t b = w->dstBinding, at = w->dstArrayElement;
    for (uint32_t i = 0; i < w->descriptorCount; i++, at++) {
        if (!slot_at(l, &b, &at)) return;
        SetBinding *sb = &s->b[b];
        sb->type = w->descriptorType;
        if (sb->count <= at) sb->count = at + 1;
        if (w->descriptorType <= VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) sb->img[at] = w->pImageInfo[i];
        else if (w->pBufferInfo) sb->buf[at] = w->pBufferInfo[i];
    }
}

// (most sets start as a copy of the one before, with what's different written over it)
static bool slot_at(const GuestSetLayout *l, uint32_t *b, uint32_t *at) {
    while (*b < SET_BINDINGS && *at >= l->count[*b]) *at -= l->count[*b], (*b)++;
    return *b < SET_BINDINGS;
}
void tape_set_copied(const VkCopyDescriptorSet *c) {
    GuestSet *from = vk_guest_get((uint64_t)c->srcSet), *to = vk_guest_get((uint64_t)c->dstSet);
    const GuestSetLayout *lf = from && from->layout ? vk_guest_get((uint64_t)from->layout) : NULL;
    const GuestSetLayout *lt = to && to->layout ? vk_guest_get((uint64_t)to->layout) : NULL;
    if (!lf || !lt) return;
    uint32_t fb = c->srcBinding, fa = c->srcArrayElement, tb = c->dstBinding, ta = c->dstArrayElement;
    for (uint32_t i = 0; i < c->descriptorCount; i++, fa++, ta++) {
        if (!slot_at(lf, &fb, &fa) || !slot_at(lt, &tb, &ta)) return;
        const SetBinding *f = &from->b[fb];
        SetBinding *t = &to->b[tb];
        if (fa >= f->count) continue;
        t->type = f->type;
        if (t->count <= ta) t->count = ta + 1;
        if (f->type <= VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) t->img[ta] = f->img[fa];
        else t->buf[ta] = f->buf[fa];
    }
}

// Samplers destroyed: a set the game has moved on from may still name one
static VkSampler *dead;
static uint32_t dead_cap;
static _Atomic uint32_t ndead;
static pthread_mutex_t dead_lock = PTHREAD_MUTEX_INITIALIZER;
void tape_sampler(VkSampler s, bool made) {
    if (!s) return;
    pthread_mutex_lock(&dead_lock);
    uint32_t n = ndead, i = 0;
    while (i < n && dead[i] != s) i++;
    if (made && i < n) dead[i] = dead[n - 1], ndead = n - 1;  // (its handle is another's now)
    else if (!made && i == n) {
        if (n == dead_cap) dead = realloc(dead, (dead_cap = dead_cap ? dead_cap * 2 : 64) * sizeof *dead);
        if (!dead) FATAL("out of memory\n");
        dead[n] = s, ndead = n + 1;
    }
    pthread_mutex_unlock(&dead_lock);
}
static bool sampler_lives(VkSampler s) {
    if (!s) return false;
    if (!ndead) return true;
    pthread_mutex_lock(&dead_lock);
    uint32_t i = 0;
    while (i < ndead && dead[i] != s) i++;
    bool lives = i == ndead;
    pthread_mutex_unlock(&dead_lock);
    return lives;
}

// Whatever of the source isn't known here, or is gone since, is left to the driver, which copies without looking
int tape_copy_writes(const VkCopyDescriptorSet *c, VkWriteDescriptorSet *w, VkDescriptorImageInfo *img, VkDescriptorBufferInfo *buf, uint32_t room) {
    const GuestSet *from = vk_guest_get((uint64_t)c->srcSet), *to = vk_guest_get((uint64_t)c->dstSet);
    const GuestSetLayout *lf = from && from->layout ? vk_guest_get((uint64_t)from->layout) : NULL;
    const GuestSetLayout *lt = to && to->layout ? vk_guest_get((uint64_t)to->layout) : NULL;
    if (!lf || !lt || c->descriptorCount > room) return -1;
    uint32_t fb = c->srcBinding, fa = c->srcArrayElement, tb = c->dstBinding, ta = c->dstArrayElement;
    int n = 0;
    for (uint32_t i = 0; i < c->descriptorCount; i++, fa++, ta++) {
        if (!slot_at(lf, &fb, &fa) || !slot_at(lt, &tb, &ta) || fa >= from->b[fb].count) return -1;
        const SetBinding *f = &from->b[fb];
        switch (f->type) {
        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER: case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
            if (f->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && !sampler_lives(f->img[fa].sampler)) return -1;
            if (!f->img[fa].imageView || !vk_guest_get((uint64_t)f->img[fa].imageView)) return -1;
            img[i] = f->img[fa];
            break;
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC: case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
            if (!f->buf[fa].buffer || !vk_guest_get((uint64_t)f->buf[fa].buffer)) return -1;
            buf[i] = f->buf[fa];
            break;
        default: return -1;
        }
        VkWriteDescriptorSet *last = n ? &w[n - 1] : NULL;
        if (last && last->dstBinding == tb && last->dstArrayElement + last->descriptorCount == ta && last->descriptorType == f->type) last->descriptorCount++;
        else w[n++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = c->dstSet, .dstBinding = tb, .dstArrayElement = ta,
                                             .descriptorCount = 1, .descriptorType = f->type, .pImageInfo = &img[i], .pBufferInfo = &buf[i]};
    }
    return n;
}

// ---- (test) LARECOMP_TAPE_DUMP=<frame>:<count>: those frames to build/tape_<n>.bin for private/tape.py
static int64_t dump_at = -2, dump_n;
static bool dumping(void) {
    if (dump_at == -2) {
        long long a = -1, n = 0;
        const char *e = getenv("LARECOMP_TAPE_DUMP");
        if (!e || sscanf(e, "%lld:%lld", &a, &n) != 2) a = -1;
        dump_n = n, dump_at = a;
    }
    return dump_at >= 0;
}
uint64_t renderer_present_count(void);
static void put(FILE *f, const void *p, size_t n) { fwrite(p, 1, n, f); }
static void put_u64(FILE *f, uint64_t v) { put(f, &v, 8); }
static void dump(uint64_t no) {
    char path[64];
    snprintf(path, sizeof path, "build/tape_%llu.bin", (unsigned long long)no);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    uint64_t pipe = 0, fb = 0, img = 0;
    uint32_t pass = 0;
    const SetCopy *set[8] = {0};
    Op verts = {0}, index = {0};
    uint8_t push[256] = {0};
    VkViewport vp = {0};
    for (uint32_t i = 0; i < frame.n; i++) {
        const Op *o = &frame.op[i];
        switch (o->kind) {
        case OP_PASS: {
            fb = (uint64_t)o->pass.bi.framebuffer, pass++;
            GuestFb *g = vk_guest_get(fb);
            img = g && g->view[0] ? (uint64_t)g->view[0]->image : 0;
            break;
        }
        case OP_PIPE: pipe = (uint64_t)o->pipe; break;
        case OP_SETS: for (uint32_t k = 0; k < o->sets.n && o->sets.first + k < 8; k++) set[o->sets.first + k] = tape_set(&frame, o->sets.set[k]); break;
        case OP_VERTS: verts = *o; break;
        case OP_INDEX: index = *o; break;
        case OP_PUSH: if (o->push.at + o->push.n <= sizeof push) memcpy(push + o->push.at, o->push.data, o->push.n); break;
        case OP_VIEW: vp = o->view; break;
        case OP_DRAW: case OP_DRAW_INDEXED: {
            put(f, "DRAW", 4);
            put(f, &pass, 4);
            put_u64(f, img), put_u64(f, pipe);
            put(f, &o->draw, sizeof o->draw);
            put(f, &vp, sizeof vp);
            put(f, push, sizeof push);
            uint32_t nb = verts.verts.n, ib = o->kind == OP_DRAW_INDEXED;
            put(f, &nb, 4), put(f, &ib, 4);
            for (uint32_t k = 0; k < nb; k++) {
                put_u64(f, (uint64_t)verts.verts.buf[k]), put_u64(f, verts.verts.at[k]);
                const uint8_t *p = tape_ptr(verts.verts.buf[k], verts.verts.at[k]);
                uint8_t v[256] = {0};
                if (p) memcpy(v, p, sizeof v);
                put(f, v, sizeof v);
            }
            put_u64(f, (uint64_t)index.index.buf), put_u64(f, index.index.at);
            for (int q = 0; q < 4; q++)
                for (int b = 0; b < SET_BINDINGS; b++) {
                    const SetCopy *g = set[q];
                    uint32_t h[2] = {0, 0};
                    for (uint32_t k = 0; g && k < g->n; k++) if (g->e[k].binding == b) h[0] = g->e[k].type, h[1]++;
                    put(f, h, 8);
                    for (uint32_t k = 0; g && k < g->n; k++) {
                        if (g->e[k].binding != b) continue;
                        if (h[0] <= VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) { put_u64(f, (uint64_t)g->e[k].img.imageView); continue; }
                        const VkDescriptorBufferInfo *bi = &g->e[k].buf;
                        const uint8_t *p = tape_ptr(bi->buffer, bi->offset);
                        uint32_t n = bi->range == VK_WHOLE_SIZE || bi->range > 4096 ? 4096 : (uint32_t)bi->range;
                        if (!p) n = 0;
                        put_u64(f, (uint64_t)bi->buffer), put_u64(f, bi->offset), put(f, &n, 4);
                        if (n) put(f, p, n);
                    }
                }
            break;
        }
        case OP_COPY: put(f, "COPY", 4), put_u64(f, (uint64_t)o->copy.from), put_u64(f, (uint64_t)o->copy.to); break;
        default: break;
        }
    }
    fclose(f);
    LOG("[tape] frame %llu: %u operations -> %s\n", (unsigned long long)no, frame.n, path);
}

const Tape *tape_present(void) {
    uint64_t no = renderer_present_count();
    if (dumping() && (int64_t)no >= dump_at && (int64_t)no < dump_at + dump_n) dump(no);
    return &frame;
}
void tape_done(void) { frame.n = frame.used = 0; }
