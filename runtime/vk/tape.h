// What the game draws in a frame, kept as it's recorded (tape.c), to be drawn again with its objects in between two
// frames' places (between.c).
#pragma once
#include "guest.h"

typedef struct { VkDeviceMemory mem; VkDeviceSize at; } GuestBuf;  // a buffer's place in its memory
typedef struct { uint8_t *ptr; VkDeviceSize at; } GuestMem;        // a block mapped: where, from which offset on
const uint8_t *tape_ptr(VkBuffer buf, VkDeviceSize at);            // host address of a buffer's byte, or NULL

// A descriptor set's contents as last written
#define SET_BINDINGS 4
#define SET_COUNT 16  // (descriptors of a binding)
typedef struct {
    VkDescriptorType type;
    uint32_t count;  // 0: not written
    union { VkDescriptorBufferInfo buf[SET_COUNT]; VkDescriptorImageInfo img[SET_COUNT]; };
} SetBinding;
typedef struct { VkDescriptorSetLayout layout; SetBinding b[SET_BINDINGS]; } GuestSet;
typedef struct { uint32_t count[SET_BINDINGS]; } GuestSetLayout;  // each binding's descriptors
typedef struct {  // what a pipeline is made with
    VkPipelineLayout layout;
    uint32_t sets;                                   // in its layout
    struct { VkFormat format; uint32_t at, binding, stride; } position;  // of a vertex (location 0)
} GuestPipe;

typedef enum { OP_PASS, OP_END, OP_PIPE, OP_SETS, OP_VERTS, OP_INDEX, OP_PUSH, OP_VIEW, OP_SCISSOR, OP_DRAW, OP_DRAW_INDEXED, OP_COPY, OP_BARRIER } OpKind;
typedef struct {
    OpKind kind;
    union {
        struct { VkRenderPassBeginInfo bi; VkClearValue clear[4]; } pass;
        VkPipeline pipe;
        struct { uint32_t first, n, set[4]; } sets;  // (set: its contents then, in the tape's bytes - tape_set)
        struct { uint32_t first, n; VkBuffer buf[8]; VkDeviceSize at[8]; } verts;
        struct { VkBuffer buf; VkDeviceSize at; VkIndexType type; } index;
        struct { VkPipelineLayout layout; VkShaderStageFlags stages; uint32_t at, n; uint8_t data[128]; } push;
        VkViewport view;
        VkRect2D scissor;
        struct { uint32_t count, instances, first, first_instance; int32_t base; } draw;
        struct { VkImage from, to; VkImageCopy r; } copy;
    };
} Op;
// A set's contents when it was bound: the game writes a set anew within the frame, once what used it is done
typedef struct {
    uint8_t binding, at, type;
    union { VkDescriptorBufferInfo buf; VkDescriptorImageInfo img; };
} SetEntry;
typedef struct { VkDescriptorSetLayout layout; uint32_t n; bool movie; SetEntry e[]; } SetCopy;
// Whether what's drawn with this set is a movie's picture: its planes are the only big one-channel textures there are
bool tape_set_movie(const GuestSet *s);
// A movie is 16:9 whatever the window: in the middle of a wider or a taller picture
VkViewport tape_movie_view(VkViewport v);
void tape_movie_sides(VkCommandBuffer cb, VkViewport all, VkViewport movie);  // black around it (in its pass, in pixels)
typedef struct { Op *op; uint32_t n, cap; uint8_t *bytes; uint32_t used, room; } Tape;
static inline const SetCopy *tape_set(const Tape *t, uint32_t at) { return at ? (const SetCopy *)(t->bytes + at) : NULL; }

bool tape_on(void);
Op *tape_op(VkCommandBuffer cb, OpKind kind);  // a new one on a command buffer's tape (tape_on first)
uint32_t tape_set_copy(VkCommandBuffer cb, VkDescriptorSet s);
void tape_begin(VkCommandBuffer cb);
void tape_submit(uint32_t n, const VkSubmitInfo *si);
void tape_layout_made(VkDescriptorSetLayout l, const VkDescriptorSetLayoutCreateInfo *ci);
void tape_set_made(VkDescriptorSet s, VkDescriptorSetLayout layout);
void tape_set_write(const VkWriteDescriptorSet *w);
void tape_set_copied(const VkCopyDescriptorSet *c);
// The copy as writes of what its source holds (up to room of each), or -1: only the driver can do this one
int tape_copy_writes(const VkCopyDescriptorSet *c, VkWriteDescriptorSet *w, VkDescriptorImageInfo *img, VkDescriptorBufferInfo *buf, uint32_t room);
void tape_sampler(VkSampler s, bool made);  // made, or about to be destroyed
const Tape *tape_present(void);  // the frame is whole: the tapes submitted since the last one, until tape_done
void tape_done(void);

// ---- between.c: frames in between the game's
int between_rate(void);  // pictures a second: 60, the game's own, or more
bool between_on(void);
void between_frame(const Tape *t, VkFormat shown_format, const float *part, int n, int *out);
VkImageView between_picture(int i);
void between_forget(void);
void between_image_gone(GuestImage *g);
void between_late(VkImage img, VkImageView view, VkFramebuffer fb);
void between_sweep(void);  // (each frame)
void between_view_gone(GuestView *v);
void between_framebuffer_gone(GuestFb *f);
