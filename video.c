/*
 * The video output of UxPlay. It has no window. Pictures of the hardware decoder are handed to FOS TV where they
 * are in memory, and others through shared memory. FOS says which one is on the screen, and the ones before it are
 * free again.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <gst/allocators/gstdmabuf.h>
#include <gst/video/gstvideosink.h>
#include <gst/video/video.h>
#include <gst/video/video-info-dma.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include "cast.h"
#include "fos_screen.h"

#define HELD 4 /* So many pictures may wait for FOS. More would leave the decoder without any. */
#define FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

typedef struct {
    ino_t memory; /* Which memory FOS knows under this number. 0 for none. */
    guint64 used;
    int file; /* Own memory, for pictures that have to be copied. */
    void *data;
    gsize size;
} Slot;

typedef struct {
    GstVideoSink parent;
    GstVideoInfo info;
    uint32_t format;
    uint64_t modifier;
    gboolean told;
    guint64 count;
    Slot slots[CAST_SINK_SLOTS];
    struct { int slot; GstBuffer *buffer; } held[HELD + 1];
    int waiting;
} FosVideoSink;

typedef struct { GstVideoSinkClass parent_class; } FosVideoSinkClass;

GType fos_video_sink_get_type(void);
G_DEFINE_TYPE(FosVideoSink, fos_video_sink, GST_TYPE_VIDEO_SINK)

static GstStaticPadTemplate pad = GST_STATIC_PAD_TEMPLATE("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
    GST_STATIC_CAPS("video/x-raw(memory:DMABuf), format=DMA_DRM, drm-format={NV12, YU12}, width=[1,4096], height=[1,4096], framerate=[0/1,240/1];"
                    "video/x-raw, format={NV12, I420, BGRx}, width=[1,4096], height=[1,4096], framerate=[0/1,240/1]"));

static gboolean give(ScreenKind kind, int a, int b, int c, int d, const void *data, gsize length, const int *files, int count) {
    ScreenPacket packet = {.kind = kind, .a = a, .b = b, .c = c, .d = d};
    char control[CMSG_SPACE(sizeof(int) * 4)] = {0};
    memcpy(packet.text, data, length);
    struct iovec part = {&packet, SCREEN_HEAD + length};
    struct msghdr message = {.msg_iov = &part, .msg_iovlen = 1};
    if (count) {
        message.msg_control = control;
        message.msg_controllen = CMSG_SPACE(sizeof(int) * (gsize)count);
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(sizeof(int) * (gsize)count);
        memcpy(CMSG_DATA(header), files, sizeof(int) * (gsize)count);
    }
    return sendmsg(SCREEN_SOCKET, &message, MSG_NOSIGNAL) > 0;
}

void fos_tell(const char *text);
void fos_tell(const char *text) {
    give(SCREEN_TELL, 0, 0, 0, 0, text, strlen(text), NULL, 0);
}

static void drop(FosVideoSink *sink, int count) {
    for (int i = 0; i < count; ++i) if (sink->held[i].buffer) gst_buffer_unref(sink->held[i].buffer);
    sink->waiting -= count;
    memmove(sink->held, sink->held + count, (gsize)sink->waiting * sizeof(sink->held[0]));
}

/* Which picture is on the screen? */
static void hear(FosVideoSink *sink) {
    int32_t number;
    while (recv(CAST_SHOWN, &number, sizeof(number), MSG_DONTWAIT) == sizeof(number))
        for (int i = sink->waiting - 1; i > 0; --i) if (sink->held[i].slot == number) {
            drop(sink, i);
            break;
        }
}

static gboolean is_held(const FosVideoSink *sink, int slot) {
    for (int i = 0; i < sink->waiting; ++i) if (sink->held[i].slot == slot) return TRUE;
    return FALSE;
}

/* The number of this memory, or the one that was not used for longest. */
static int slot_find(FosVideoSink *sink, ino_t memory, gboolean *known) {
    int best = -1;
    *known = FALSE;
    for (int i = 0; i < CAST_SINK_SLOTS; ++i) {
        if (memory && sink->slots[i].memory == memory) {
            *known = TRUE;
            return i;
        }
        if (!is_held(sink, i) && (best < 0 || sink->slots[i].used < sink->slots[best].used)) best = i;
    }
    return best;
}

static void slots_free(FosVideoSink *sink) {
    drop(sink, sink->waiting);
    for (int i = 0; i < CAST_SINK_SLOTS; ++i) {
        Slot *slot = &sink->slots[i];
        if (slot->memory) give(SCREEN_LOST, i, 0, 0, 0, "", 0, NULL, 0);
        if (slot->data) {
            munmap(slot->data, slot->size);
            close(slot->file);
        }
        memset(slot, 0, sizeof(*slot));
    }
}

static gboolean video_set_caps(GstBaseSink *base, GstCaps *caps) {
    FosVideoSink *sink = (FosVideoSink *)base;
    GstVideoInfo info;
    uint32_t format = 0;
    uint64_t modifier = 0;
    if (gst_video_is_dma_drm_caps(caps)) {
        GstVideoInfoDmaDrm drm;
        if (!gst_video_info_dma_drm_from_caps(&drm, caps)) return FALSE;
        info = drm.vinfo;
        format = drm.drm_fourcc;
        modifier = drm.drm_modifier;
    } else {
        if (!gst_video_info_from_caps(&info, caps)) return FALSE;
        GstVideoFormat name = GST_VIDEO_INFO_FORMAT(&info);
        format = name == GST_VIDEO_FORMAT_NV12 ? FOURCC('N', 'V', '1', '2') : name == GST_VIDEO_FORMAT_I420 ? FOURCC('Y', 'U', '1', '2') : FOURCC('X', 'R', '2', '4');
    }
    GST_OBJECT_LOCK(sink);
    slots_free(sink);
    sink->info = info;
    sink->format = format;
    sink->modifier = modifier;
    sink->told = FALSE;
    GST_OBJECT_UNLOCK(sink);
    GST_VIDEO_SINK_WIDTH(sink) = GST_VIDEO_INFO_WIDTH(&info);
    GST_VIDEO_SINK_HEIGHT(sink) = GST_VIDEO_INFO_HEIGHT(&info);
    return TRUE;
}

static gboolean video_propose(GstBaseSink *base, GstQuery *query) {
    GstCaps *caps;
    (void)base;
    gst_query_parse_allocation(query, &caps, NULL);
    if (!caps) return FALSE;
    gst_query_add_allocation_meta(query, GST_VIDEO_META_API_TYPE, NULL);
    /* No pool, but as many pictures as are held here. */
    gst_query_add_allocation_pool(query, NULL, 0, HELD + 2, 0);
    return TRUE;
}

/* A picture of the decoder. Returns its number, or -1 when its memory cannot be handed over. */
static int show_shared(FosVideoSink *sink, GstBuffer *buffer) {
    const GstVideoMeta *meta = gst_buffer_get_video_meta(buffer);
    const GstVideoInfo *info = &sink->info;
    guint count = meta ? meta->n_planes : GST_VIDEO_INFO_N_PLANES(info);
    struct { ScreenPlanes planes; ScreenColors colors; } text = {0};
    struct stat status;
    int files[4];
    if (count < 1 || count > 4) return -1;
    text.planes.modifier = sink->modifier;
    text.planes.planes = count;
    for (guint i = 0; i < count; ++i) {
        guint index, length;
        gsize skip;
        if (!gst_buffer_find_memory(buffer, meta ? meta->offset[i] : GST_VIDEO_INFO_PLANE_OFFSET(info, i), 1, &index, &length, &skip)) return -1;
        GstMemory *memory = gst_buffer_peek_memory(buffer, index);
        if (!gst_is_dmabuf_memory(memory)) return -1;
        files[i] = gst_dmabuf_memory_get_fd(memory);
        text.planes.offsets[i] = (uint32_t)(memory->offset + skip);
        text.planes.strides[i] = (uint32_t)(meta ? meta->stride[i] : GST_VIDEO_INFO_PLANE_STRIDE(info, i));
    }
    text.colors.matrix = info->colorimetry.matrix == GST_VIDEO_COLOR_MATRIX_BT601 ? 601 : 709;
    text.colors.full = info->colorimetry.range == GST_VIDEO_COLOR_RANGE_0_255;
    if (fstat(files[0], &status) != 0) return -1;
    gboolean known;
    int slot = slot_find(sink, status.st_ino, &known);
    if (slot < 0) return -1;
    if (!known) {
        if (!give(SCREEN_BUFFER, slot, GST_VIDEO_INFO_WIDTH(info), GST_VIDEO_INFO_HEIGHT(info), (int)sink->format, &text, sizeof(text), files, (int)count)) return -1;
        sink->slots[slot].memory = status.st_ino;
    }
    return slot;
}

static int show_copied(FosVideoSink *sink, GstBuffer *buffer) {
    int width = GST_VIDEO_INFO_WIDTH(&sink->info), height = GST_VIDEO_INFO_HEIGHT(&sink->info);
    gboolean known;
    GstVideoFrame frame;
    int number = slot_find(sink, 0, &known);
    if (number < 0) return -1;
    Slot *slot = &sink->slots[number];
    ScreenPlanes planes = {.strides = {(uint32_t)width * 4}};
    if (!slot->data) {
        slot->size = (gsize)width * 4 * (gsize)height;
        slot->file = memfd_create("fos-picture", MFD_CLOEXEC);
        void *data = slot->file >= 0 && ftruncate(slot->file, (off_t)slot->size) == 0 ? mmap(NULL, slot->size, PROT_READ | PROT_WRITE, MAP_SHARED, slot->file, 0) : MAP_FAILED;
        if (data == MAP_FAILED || !give(SCREEN_BUFFER, number, width, height, (int)sink->format, &planes, sizeof(planes), &slot->file, 1)) {
            if (data != MAP_FAILED) munmap(data, slot->size);
            if (slot->file >= 0) close(slot->file);
            return -1;
        }
        slot->data = data;
        slot->memory = 1;
    }
    if (!gst_video_frame_map(&frame, &sink->info, buffer, GST_MAP_READ)) return -1;
    for (int y = 0; y < height; ++y)
        memcpy((char *)slot->data + (gsize)y * (gsize)width * 4, (char *)GST_VIDEO_FRAME_PLANE_DATA(&frame, 0) + (gssize)y * GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0), (gsize)width * 4);
    gst_video_frame_unmap(&frame);
    return number;
}

static GstFlowReturn video_show(GstVideoSink *base, GstBuffer *buffer) {
    FosVideoSink *sink = (FosVideoSink *)base;
    GST_OBJECT_LOCK(sink);
    hear(sink);
    if (sink->waiting < HELD) { /* Otherwise FOS is behind, and this picture is left out. */
        gboolean plain = sink->format == FOURCC('X', 'R', '2', '4');
        int slot = plain ? show_copied(sink, buffer) : show_shared(sink, buffer);
        if (slot < 0) {
            GST_OBJECT_UNLOCK(sink);
            GST_ELEMENT_ERROR(sink, RESOURCE, WRITE, ("A picture could not be handed over"), ("%s", g_strerror(errno)));
            return GST_FLOW_ERROR;
        }
        if (!sink->told) {
            char text[48];
            g_snprintf(text, sizeof(text), "video %d %d", GST_VIDEO_INFO_WIDTH(&sink->info), GST_VIDEO_INFO_HEIGHT(&sink->info));
            fos_tell(text);
            sink->told = TRUE;
        }
        sink->slots[slot].used = ++sink->count;
        sink->held[sink->waiting].slot = slot;
        sink->held[sink->waiting++].buffer = plain ? NULL : gst_buffer_ref(buffer);
        give(SCREEN_FRAME, slot, 0, 0, 0, "", 0, NULL, 0);
    }
    GST_OBJECT_UNLOCK(sink);
    return GST_FLOW_OK;
}

static gboolean video_stop(GstBaseSink *base) {
    FosVideoSink *sink = (FosVideoSink *)base;
    GST_OBJECT_LOCK(sink);
    if (sink->told) fos_tell("video 0 0");
    sink->told = FALSE;
    slots_free(sink);
    GST_OBJECT_UNLOCK(sink);
    return TRUE;
}

static void fos_video_sink_init(FosVideoSink *sink) {
    (void)sink;
}

static void fos_video_sink_class_init(FosVideoSinkClass *class) {
    GstElementClass *element = GST_ELEMENT_CLASS(class);
    gst_element_class_add_static_pad_template(element, &pad);
    gst_element_class_set_static_metadata(element, "FOS TV pictures", "Sink/Video", "Hands the pictures to FOS TV", "FOS TV");
    GST_BASE_SINK_CLASS(class)->set_caps = video_set_caps;
    GST_BASE_SINK_CLASS(class)->propose_allocation = video_propose;
    GST_BASE_SINK_CLASS(class)->stop = video_stop;
    GST_VIDEO_SINK_CLASS(class)->show_frame = video_show;
}
