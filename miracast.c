/*
 * Miracast: the receiver for Android and Windows. FOS TV makes the Wi-Fi connection to the device and starts this
 * program with its address. It asks for the picture (RTSP, Wi-Fi Display 1.0) and gives picture and sound to the
 * sinks of video.c and audio.c.
 *
 *     fos-miracast ADDRESS PORT hardware|plain
 *
 * Ends with 0 when the device ends the connection, and with 1 when there was none.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <gst/gst.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MEDIA_PORT 1028
#define CONNECT_MS 40000 /* A phone may need that long for its address. */

typedef struct {
    int file;
    char data[16384];
    size_t used;
    int number;          /* Of the last request sent. */
    int setup, play;     /* Numbers of these requests, 0 before they are sent. */
    char url[256], session[128], address[64];
    bool hardware, playing, over;
    GstElement *pipeline, *jitter;
    guint64 lost;
    int64_t asked; /* For a complete picture. */
} Sink;

static volatile sig_atomic_t stopping;
static void on_signal(int number) { (void)number; stopping = 1; }

static int64_t now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

/* What the receiver can do. The numbers are bit fields of the standard: H.264 up to level 4.1 with 640x480p60,
 * 1280x720p30 and p60, and 1920x1080p30, stereo sound as PCM or AAC, and no copy protection. */
static const struct { const char *name, *value; } abilities[] = {
    {"wfd_video_formats", "38 00 02 08 000000E1 00000000 00000000 00 0000 0000 00 none none, 01 08 000000E1 00000000 00000000 00 0000 0000 00 none none"},
    {"wfd_audio_codecs", "LPCM 00000002 00, AAC 00000001 00"},
    {"wfd_client_rtp_ports", "RTP/AVP/UDP;unicast 1028 0 mode=play"},
    {"wfd_connector_type", "05"},
};

static bool put(Sink *sink, const char *text) {
    size_t length = strlen(text), done = 0;
    if (getenv("FOS_TEST_CAST")) fprintf(stderr, "miracast > %.*s\n", (int)strcspn(text, "\r"), text);
    while (done < length) {
        ssize_t count = send(sink->file, text + done, length - done, MSG_NOSIGNAL);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return !(sink->over = true);
        done += (size_t)count;
    }
    return true;
}

__attribute__((format(printf, 4, 5))) static int ask(Sink *sink, const char *method, const char *url, const char *format, ...) {
    char more[512], text[1200];
    va_list values;
    va_start(values, format);
    vsnprintf(more, sizeof(more), format, values);
    va_end(values);
    snprintf(text, sizeof(text), "%s %s RTSP/1.0\r\nCSeq: %d\r\n%s\r\n", method, url, ++sink->number, more);
    put(sink, text);
    return sink->number;
}

static void ask_picture(Sink *sink) {
    static const char body[] = "wfd_idr_request\r\n";
    if (!sink->session[0] || now_ms() - sink->asked < 1000) return;
    sink->asked = now_ms();
    char text[512];
    snprintf(text, sizeof(text), "SET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\nCSeq: %d\r\nSession: %s\r\nContent-Type: text/parameters\r\nContent-Length: %d\r\n\r\n%s",
             ++sink->number, sink->session, (int)strlen(body), body);
    put(sink, text);
}

/* The value of a header, or of a line in the body. */
static bool field(const char *text, const char *name, char *value, size_t size) {
    size_t length = strlen(name);
    for (const char *line = text; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
        if (strncasecmp(line, name, length) != 0 || line[length] != ':') continue;
        line += length + 1;
        line += strspn(line, " \t");
        snprintf(value, size, "%.*s", (int)strcspn(line, "\r\n"), line);
        return true;
    }
    value[0] = '\0';
    return false;
}

/* PCM in a transport stream of Wi-Fi Display: four bytes in front of each piece, and the high byte first. */
static GstPadProbeReturn pcm_probe(GstPad *pad, GstPadProbeInfo *info, gpointer data) {
    (void)pad;
    (void)data;
    if (info->type & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM) {
        if (GST_EVENT_TYPE(info->data) != GST_EVENT_CAPS) return GST_PAD_PROBE_OK;
        GstCaps *caps = gst_caps_from_string("audio/x-raw,format=S16BE,layout=interleaved,rate=48000,channels=2,channel-mask=(bitmask)3");
        gst_event_unref(info->data);
        info->data = gst_event_new_caps(caps);
        gst_caps_unref(caps);
        return GST_PAD_PROBE_OK;
    }
    GstBuffer *whole = info->data;
    gsize size = gst_buffer_get_size(whole);
    static bool told;
    unsigned char head[4] = {0};
    gst_buffer_extract(whole, 0, head, sizeof(head));
    if (!told && getenv("FOS_TEST_CAST")) fprintf(stderr, "miracast sound %d bytes, %02x%02x%02x%02x\n", (int)size, head[0], head[1], head[2], head[3]);
    told = true;
    if (size < 8) return GST_PAD_PROBE_DROP;
    info->data = gst_buffer_copy_region(whole, GST_BUFFER_COPY_ALL, 4, (size - 4) & ~(gsize)3);
    gst_buffer_unref(whole);
    return GST_PAD_PROBE_OK;
}

static void on_pad(GstElement *demux, GstPad *pad, gpointer data) {
    Sink *sink = data;
    GstCaps *caps = gst_pad_get_current_caps(pad);
    if (!caps) caps = gst_pad_query_caps(pad, NULL);
    const char *name = gst_structure_get_name(gst_caps_get_structure(caps, 0)), *chain = NULL;
    bool pcm = strcmp(name, "audio/x-private-ts-lpcm") == 0 || strcmp(name, "audio/x-private2-lpcm") == 0;
    (void)demux;
    if (getenv("FOS_TEST_CAST")) fprintf(stderr, "miracast stream %s\n", name);
    /* Late pictures are shown all the same. To leave them out would only make it worse. */
    if (strcmp(name, "video/x-h264") == 0)
        chain = sink->hardware ? "queue ! h264parse ! v4l2h264dec capture-io-mode=dmabuf ! fosvideosink max-lateness=-1 qos=false"
                               : "queue ! h264parse ! avdec_h264 ! videoconvert ! video/x-raw,format=BGRx ! fosvideosink max-lateness=-1 qos=false";
    else if (pcm) chain = "queue ! audioconvert ! audioresample ! fossink";
    else if (strcmp(name, "audio/mpeg") == 0) chain = "queue ! aacparse ! avdec_aac ! audioconvert ! audioresample ! fossink";
    gst_caps_unref(caps);
    GstElement *bin = chain ? gst_parse_bin_from_description(chain, TRUE, NULL) : gst_parse_bin_from_description("fakesink sync=false async=false", TRUE, NULL);
    if (!bin) return;
    if (pcm) gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, pcm_probe, NULL, NULL);
    gst_bin_add(GST_BIN(sink->pipeline), bin);
    GstPad *into = gst_element_get_static_pad(bin, "sink");
    if (gst_pad_link_full(pad, into, GST_PAD_LINK_CHECK_NOTHING) != GST_PAD_LINK_OK) fprintf(stderr, "fos-miracast: a stream has no place\n");
    gst_object_unref(into);
    gst_element_sync_state_with_parent(bin);
}

static bool media_start(Sink *sink) {
    char text[600];
    /* Only this device can reach the port, because it is open on the address of its own network only. */
    snprintf(text, sizeof(text),
        "udpsrc address=%s port=%d buffer-size=2000000 caps=\"application/x-rtp,media=(string)video,clock-rate=(int)90000,encoding-name=(string)MP2T,payload=(int)33\" ! "
        "rtpjitterbuffer name=jitter latency=80 ! rtpmp2tdepay ! tsdemux name=demux latency=60", sink->address, MEDIA_PORT);
    sink->pipeline = gst_parse_launch(text, NULL);
    if (!sink->pipeline) return false;
    sink->jitter = gst_bin_get_by_name(GST_BIN(sink->pipeline), "jitter");
    GstElement *demux = gst_bin_get_by_name(GST_BIN(sink->pipeline), "demux");
    g_signal_connect(demux, "pad-added", G_CALLBACK(on_pad), sink);
    gst_object_unref(demux);
    return gst_element_set_state(sink->pipeline, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE;
}

/* A request of the device. */
static void answer(Sink *sink, const char *head, const char *body) {
    char number[24], text[4096], value[300], reply[3000] = "";
    size_t used = 0;
    field(head, "CSeq", number, sizeof(number));
    if (strncmp(head, "GET_PARAMETER ", 14) == 0) {
        /* The body has one name in each line. An empty one asks whether anybody is still here. */
        for (const char *line = body; *line; line += strcspn(line, "\n"), line += *line == '\n') {
            int length = (int)strcspn(line, "\r\n");
            const char *found = "none";
            if (length < 1 || length > 80) continue;
            for (size_t i = 0; i < sizeof(abilities) / sizeof(abilities[0]); ++i)
                if (strlen(abilities[i].name) == (size_t)length && strncmp(line, abilities[i].name, (size_t)length) == 0) found = abilities[i].value;
            int count = snprintf(reply + used, sizeof(reply) - used, "%.*s: %s\r\n", length, line, found);
            if (count < 0 || (size_t)count >= sizeof(reply) - used) {
                reply[used] = '\0';
                break;
            }
            used += (size_t)count;
        }
    }
    char length[80] = "";
    if (used) snprintf(length, sizeof(length), "Content-Type: text/parameters\r\nContent-Length: %d\r\n", (int)used);
    snprintf(text, sizeof(text), "RTSP/1.0 200 OK\r\nCSeq: %s\r\n%s%s\r\n%s", number,
             strncmp(head, "OPTIONS ", 8) == 0 ? "Public: org.wfa.wfd1.0, GET_PARAMETER, SET_PARAMETER\r\n" : "", length, reply);
    put(sink, text);
    if (strncmp(head, "OPTIONS ", 8) == 0 && sink->number == 0) {
        ask(sink, "OPTIONS", "*", "Require: org.wfa.wfd1.0\r\n");
    } else if (strncmp(head, "SET_PARAMETER ", 14) == 0) {
        if (field(body, "wfd_presentation_URL", value, sizeof(value))) {
            value[strcspn(value, " ")] = '\0';
            if (strncmp(value, "rtsp://", 7) == 0) snprintf(sink->url, sizeof(sink->url), "%.250s", value);
        }
        if (!field(body, "wfd_trigger_method", value, sizeof(value))) return;
        if (strcmp(value, "SETUP") == 0 && !sink->setup) {
            if (!sink->url[0]) snprintf(sink->url, sizeof(sink->url), "rtsp://localhost/wfd1.0/streamid=0");
            if (!sink->pipeline && !media_start(sink)) {
                sink->over = true;
                return;
            }
            sink->setup = ask(sink, "SETUP", sink->url, "Transport: RTP/AVP/UDP;unicast;client_port=%d\r\n", MEDIA_PORT);
        } else if (strcmp(value, "TEARDOWN") == 0) {
            ask(sink, "TEARDOWN", sink->url, "Session: %s\r\n", sink->session);
            sink->over = true;
        } else if (strcmp(value, "PAUSE") == 0 || strcmp(value, "PLAY") == 0) ask(sink, value, sink->url, "Session: %s\r\n", sink->session);
    }
}

/* What the device says to a request of ours. */
static void answered(Sink *sink, const char *head) {
    char value[128];
    field(head, "CSeq", value, sizeof(value));
    int number = atoi(value), status = atoi(head + 9);
    if (status == 200 && number == sink->setup && !sink->play && field(head, "Session", sink->session, sizeof(sink->session))) {
        sink->session[strcspn(sink->session, ";")] = '\0';
        sink->play = ask(sink, "PLAY", sink->url, "Session: %s\r\n", sink->session);
    } else if (status == 200 && number == sink->play && sink->play) {
        sink->playing = true;
        sink->asked = now_ms();
    } else if (status >= 300 && number && (number == sink->setup || number == sink->play)) sink->over = true;
}

static bool hear(Sink *sink) {
    ssize_t count = recv(sink->file, sink->data + sink->used, sizeof(sink->data) - 1 - sink->used, MSG_DONTWAIT);
    if (count < 0 && (errno == EAGAIN || errno == EINTR)) return true;
    if (count <= 0) return false;
    sink->used += (size_t)count;
    for (;;) {
        sink->data[sink->used] = '\0';
        char *end = strstr(sink->data, "\r\n\r\n"), value[24], kept;
        if (!end) break;
        end[2] = '\0';
        field(sink->data, "Content-Length", value, sizeof(value));
        long length = strtol(value, NULL, 10);
        char *body = end + 4;
        if (length < 0 || length > (long)sizeof(sink->data) / 2) return false;
        if (sink->used - (size_t)(body - sink->data) < (size_t)length) {
            end[2] = '\r';
            break;
        }
        kept = body[length];
        body[length] = '\0';
        if (getenv("FOS_TEST_CAST")) fprintf(stderr, "miracast < %.*s\n", (int)strcspn(sink->data, "\r"), sink->data);
        if (strncmp(sink->data, "RTSP/1.0 ", 9) == 0) answered(sink, sink->data);
        else answer(sink, sink->data, body);
        body[length] = kept;
        sink->used -= (size_t)(body + length - sink->data);
        memmove(sink->data, body + length, sink->used);
    }
    return sink->used + 1 < sizeof(sink->data);
}

static bool reach(Sink *sink, const char *address, int port) {
    struct sockaddr_in there = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)}, here;
    int64_t limit = now_ms() + CONNECT_MS;
    if (inet_pton(AF_INET, address, &there.sin_addr) != 1 || port < 1 || port > 65535) return false;
    while (!stopping && now_ms() < limit) {
        sink->file = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (sink->file < 0) return false;
        int error = connect(sink->file, (struct sockaddr *)&there, sizeof(there)) == 0 ? 0 : errno;
        struct pollfd wait = {.fd = sink->file, .events = POLLOUT};
        socklen_t length = sizeof(error);
        if (error == EINPROGRESS && (poll(&wait, 1, 2000) != 1 || getsockopt(sink->file, SOL_SOCKET, SO_ERROR, &error, &length) != 0)) error = ETIMEDOUT;
        length = sizeof(here);
        if (error == 0 && getsockname(sink->file, (struct sockaddr *)&here, &length) == 0) {
            inet_ntop(AF_INET, &here.sin_addr, sink->address, sizeof(sink->address));
            fcntl(sink->file, F_SETFL, 0);
            setsockopt(sink->file, IPPROTO_TCP, TCP_NODELAY, &(int){1}, sizeof(int));
            /* A device that has walked away is noticed after some seconds. */
            setsockopt(sink->file, SOL_SOCKET, SO_KEEPALIVE, &(int){1}, sizeof(int));
            setsockopt(sink->file, IPPROTO_TCP, TCP_KEEPIDLE, &(int){5}, sizeof(int));
            setsockopt(sink->file, IPPROTO_TCP, TCP_KEEPINTVL, &(int){3}, sizeof(int));
            setsockopt(sink->file, IPPROTO_TCP, TCP_KEEPCNT, &(int){4}, sizeof(int));
            setsockopt(sink->file, IPPROTO_TCP, TCP_USER_TIMEOUT, &(int){15000}, sizeof(int));
            return true;
        }
        close(sink->file);
        sink->file = -1;
        usleep(300000);
    }
    return false;
}

/* Ask for a complete picture when something got lost on the way. */
static void media_watch(Sink *sink) {
    GstStructure *stats = NULL;
    guint64 lost = 0;
    if (!sink->jitter || !sink->playing) return;
    g_object_get(sink->jitter, "stats", &stats, NULL);
    if (!stats) return;
    if (gst_structure_get_uint64(stats, "num-lost", &lost) && lost != sink->lost) {
        ask_picture(sink);
        if (sink->asked == 0 || now_ms() - sink->asked < 200) sink->lost = lost;
    }
    gst_structure_free(stats);
}

int main(int count, char **arguments) {
    static Sink sink = {.file = -1};
    if (count != 4) return 2;
    gst_init(NULL, NULL);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    sink.hardware = strcmp(arguments[3], "hardware") == 0;
    if (!reach(&sink, arguments[1], atoi(arguments[2]))) return 1;
    while (!stopping && !sink.over) {
        struct pollfd wait = {.fd = sink.file, .events = POLLIN};
        if (poll(&wait, 1, 250) > 0 && !hear(&sink)) break;
        media_watch(&sink);
        GstBus *bus = sink.pipeline ? gst_element_get_bus(sink.pipeline) : NULL;
        for (GstMessage *message; bus && (message = gst_bus_pop(bus)); gst_message_unref(message)) {
            if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_LATENCY) gst_bin_recalculate_latency(GST_BIN(sink.pipeline));
            if (GST_MESSAGE_TYPE(message) != GST_MESSAGE_ERROR) continue;
            GError *error = NULL;
            char *more = NULL;
            gst_message_parse_error(message, &error, &more);
            fprintf(stderr, "fos-miracast: %s %s\n", error->message, more ? more : "");
            g_clear_error(&error);
            g_free(more);
            sink.over = true;
        }
        if (bus) gst_object_unref(bus);
    }
    if (stopping && sink.session[0]) ask(&sink, "TEARDOWN", sink.url, "Session: %s\r\n", sink.session);
    if (sink.pipeline) gst_element_set_state(sink.pipeline, GST_STATE_NULL);
    return sink.playing ? 0 : 1;
}
