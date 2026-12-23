/*
 * The sound output of UxPlay. It opens no sound device. It hands the sound to FOS TV through a socket,
 * and FOS plays it on the TV or on a Bluetooth speaker, with the volume of the system.
 *
 * After it connects, it receives a piece of memory where FOS counts the frames that were heard. The delay
 * that GStreamer needs to keep picture and sound together is the difference to the frames written.
 */
#include <errno.h>
#include <gst/audio/gstaudiosink.h>
#include <poll.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define SOCKET "sound"
#define RATE 48000
#define FRAME 4

typedef struct {
    GstAudioSink parent;
    int fd;
    _Atomic uint32_t *heard;
    uint32_t written;
} FosSink;

typedef struct { GstAudioSinkClass parent_class; } FosSinkClass;

void fos_tell(const char *text); /* See video.c. */
GType fos_sink_get_type(void);
G_DEFINE_TYPE(FosSink, fos_sink, GST_TYPE_AUDIO_SINK)

static GstStaticPadTemplate pad = GST_STATIC_PAD_TEMPLATE("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
    GST_STATIC_CAPS("audio/x-raw, format=S16LE, layout=interleaved, rate=48000, channels=2"));

static gboolean sink_close(GstAudioSink *base) {
    FosSink *sink = (FosSink *)base;
    if (sink->heard) {
        munmap((void *)sink->heard, 4096);
        fos_tell("sound 0");
    }
    if (sink->fd >= 0) close(sink->fd);
    sink->heard = NULL;
    sink->fd = -1;
    return TRUE;
}

static gboolean sink_open(GstAudioSink *base) {
    FosSink *sink = (FosSink *)base;
    struct sockaddr_un address = {.sun_family = AF_UNIX, .sun_path = ""};
    const char *run = g_getenv("XDG_RUNTIME_DIR");
    g_snprintf(address.sun_path, sizeof(address.sun_path), "%s/" SOCKET, run ? run : "/run/web");
    char byte, control[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec part = {&byte, 1};
    struct msghdr message = {.msg_iov = &part, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
    struct pollfd wait = {.events = POLLIN};
    sink->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sink->fd < 0 || connect(sink->fd, (struct sockaddr *)&address, sizeof(address)) != 0) goto failed;
    /* About 40 ms, so that a pause is heard at once. */
    setsockopt(sink->fd, SOL_SOCKET, SO_SNDBUF, &(int){4096}, sizeof(int));
    wait.fd = sink->fd;
    if (poll(&wait, 1, 3000) != 1 || recvmsg(sink->fd, &message, MSG_CMSG_CLOEXEC) != 1) goto failed;
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    if (!header || header->cmsg_type != SCM_RIGHTS) goto failed;
    int memory;
    memcpy(&memory, CMSG_DATA(header), sizeof(memory));
    void *shared = mmap(NULL, 4096, PROT_READ, MAP_SHARED, memory, 0);
    close(memory);
    if (shared == MAP_FAILED) goto failed;
    sink->heard = shared;
    sink->written = 0;
    return TRUE;
failed:
    GST_ELEMENT_ERROR(sink, RESOURCE, OPEN_WRITE, ("FOS TV takes no sound"), ("%s", g_strerror(errno)));
    sink_close(base);
    return FALSE;
}

static gboolean sink_prepare(GstAudioSink *base, GstAudioRingBufferSpec *spec) {
    (void)base;
    spec->segsize = 480 * FRAME;
    spec->segtotal = 8;
    return TRUE;
}

static gboolean sink_unprepare(GstAudioSink *base) {
    (void)base;
    return TRUE;
}

static gint sink_write(GstAudioSink *base, gpointer data, guint length) {
    FosSink *sink = (FosSink *)base;
    guint done = 0;
    while (done < length) {
        ssize_t count = send(sink->fd, (char *)data + done, length - done, MSG_NOSIGNAL);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return -1;
        done += (guint)count;
    }
    sink->written += length / FRAME;
    return (gint)length;
}

static guint sink_delay(GstAudioSink *base) {
    FosSink *sink = (FosSink *)base;
    if (!sink->heard) return 0;
    uint32_t left = sink->written - atomic_load(sink->heard);
    return left > RATE ? 0 : left;
}

static void sink_reset(GstAudioSink *base) {
    (void)base;
}

static void fos_sink_init(FosSink *sink) {
    sink->fd = -1;
}

static void fos_sink_class_init(FosSinkClass *class) {
    GstElementClass *element = GST_ELEMENT_CLASS(class);
    GstAudioSinkClass *audio = GST_AUDIO_SINK_CLASS(class);
    gst_element_class_add_static_pad_template(element, &pad);
    gst_element_class_set_static_metadata(element, "FOS TV sound", "Sink/Audio", "Hands the sound to FOS TV", "FOS TV");
    audio->open = sink_open;
    audio->close = sink_close;
    audio->prepare = sink_prepare;
    audio->unprepare = sink_unprepare;
    audio->write = sink_write;
    audio->delay = sink_delay;
    audio->reset = sink_reset;
}

GType fos_video_sink_get_type(void);

static gboolean plugin_init(GstPlugin *plugin) {
    return gst_element_register(plugin, "fossink", GST_RANK_PRIMARY + 100, fos_sink_get_type()) &&
           gst_element_register(plugin, "fosvideosink", GST_RANK_PRIMARY + 100, fos_video_sink_get_type());
}

#define PACKAGE "fos-app-cast"
GST_PLUGIN_DEFINE(GST_VERSION_MAJOR, GST_VERSION_MINOR, fos, "Pictures and sound for FOS TV", plugin_init, "1.0", "GPL", "FOS TV", "https://github.com/ferdisahin/fos-tv")
