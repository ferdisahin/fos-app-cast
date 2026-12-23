/*
 * FOS Cast: shows the screen, the films and the music of phones and computers on FOS TV.
 *
 * The work of AirPlay is done by UxPlay, which runs as a child. This program starts it, reads from its output who
 * connects and which code the viewer has to enter, and tells FOS TV. The pictures and the sound go to FOS straight
 * from the sinks in UxPlay, see video.c and audio.c. When FOS has a Wi-Fi connection to an Android or Windows device,
 * miracast.c runs in place of UxPlay until that ends.
 *
 * Words to FOS: ready, code NNNN, name NAME, video W H, sound 0|1, song TITLE\nARTIST\nALBUM, cover 0|1, idle, gone, offline, failed.
 * Words from FOS: name NAME (of this device), stop (end the connection), forget (all known devices), source ADDRESS PORT, end.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <gst/app/gstappsink.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "cast.h"
#include "fos_screen.h"

#define COVER_SIZE 640
#define ABOUT "/tmp/song"
#define COVER "/tmp/cover"
#define CLIENTS "/data/clients"

typedef struct {
    pid_t child;
    int output, shown; /* From UxPlay, and to its video sink. */
    char line[2048];
    size_t used;
    bool plain, miracast;
    char source[2][32];
    int width, height;
    char name[64];
    uint32_t network; /* A sum of the addresses that it was started with. */
    int failures;
    int64_t started, next;
    bool busy; /* Somebody is connected. */
    struct timespec song, cover;
    off_t cover_size;
    int cover_turn;
    bool has_cover;
} Cast;

static int64_t now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static bool give(ScreenKind kind, int a, int b, int c, int d, const void *data, size_t length, int file) {
    ScreenPacket packet = {.kind = kind, .a = a, .b = b, .c = c, .d = d};
    char control[CMSG_SPACE(sizeof(int))] = {0};
    if (length > sizeof(packet.text) - 1) length = sizeof(packet.text) - 1;
    memcpy(packet.text, data, length);
    struct iovec part = {&packet, SCREEN_HEAD + length};
    struct msghdr message = {.msg_iov = &part, .msg_iovlen = 1};
    if (file >= 0) {
        message.msg_control = control;
        message.msg_controllen = sizeof(control);
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(header), &file, sizeof(int));
    }
    return sendmsg(SCREEN_SOCKET, &message, MSG_NOSIGNAL) > 0;
}

__attribute__((format(printf, 1, 2))) static void tell(const char *format, ...) {
    char text[1200];
    va_list values;
    va_start(values, format);
    vsnprintf(text, sizeof(text), format, values);
    va_end(values);
    give(SCREEN_TELL, 0, 0, 0, 0, text, strlen(text), -1);
}

/* 0 without a network. */
static uint32_t network_now(void) {
    struct ifaddrs *list;
    uint32_t sum = 0;
    if (getifaddrs(&list) != 0) return 0;
    for (struct ifaddrs *entry = list; entry; entry = entry->ifa_next) {
        if (!entry->ifa_addr || entry->ifa_addr->sa_family != AF_INET || !(entry->ifa_flags & IFF_UP) || (entry->ifa_flags & IFF_LOOPBACK)) continue;
        uint32_t address = ntohl(((struct sockaddr_in *)entry->ifa_addr)->sin_addr.s_addr);
        if (address >> 16 != 0xa9fe && strncmp(entry->ifa_name, "p2p-", 4) != 0) sum = sum * 31 + address; /* One that nobody gave does not count, and neither does Miracast. */
    }
    freeifaddrs(list);
    return sum;
}

static bool decoder_here(void) {
    for (int i = 10; i < 13; ++i) {
        char path[24];
        snprintf(path, sizeof(path), "/dev/video%d", i);
        if (access(path, R_OK | W_OK) == 0) return true;
    }
    return false;
}

static void cast_stop(Cast *cast) {
    if (cast->child > 0) {
        /* It says goodbye to the network, so that phones do not list it any longer. */
        kill(cast->child, SIGTERM);
        int64_t limit = now_ms() + 1500;
        while (waitpid(cast->child, NULL, WNOHANG) == 0) {
            if (now_ms() > limit) kill(cast->child, SIGKILL);
            usleep(10000);
        }
    }
    if (cast->output >= 0) close(cast->output);
    if (cast->shown >= 0) close(cast->shown);
    cast->child = 0;
    cast->output = cast->shown = -1;
    cast->used = 0;
    cast->busy = cast->miracast = false;
}

static bool cast_start(Cast *cast, bool miracast) {
    extern char **environ;
    int shown[2];
    char size[32];
    cast_stop(cast);
    cast->started = now_ms();
    /* A terminal and not a pipe, because UxPlay would keep its words back until there are 4096 bytes of them. */
    int terminal = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    char *name = terminal >= 0 && grantpt(terminal) == 0 && unlockpt(terminal) == 0 ? ptsname(terminal) : NULL;
    int text = name ? open(name, O_RDWR | O_NOCTTY | O_CLOEXEC) : -1;
    if (text < 0 || socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, shown) != 0) {
        if (text >= 0) close(text);
        if (terminal >= 0) close(terminal);
        return false;
    }
    /* The files have to be there, and may not have more than one owner. */
    int file = open(CLIENTS, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (file >= 0) close(file);
    unlink(ABOUT);
    unlink(COVER);
    snprintf(size, sizeof(size), "%dx%d@30", cast->width, cast->height);
    bool hardware = !cast->plain && decoder_here();
    char *arguments[] = {"uxplay", "-n", cast->name, "-nh", "-pin", "-reg", CLIENTS, "-key", "/data/key", "-s", size, "-fps", "30", "-nofreeze", "-reset", "30",
        "-vd", hardware ? "v4l2h264dec capture-io-mode=dmabuf" : "avdec_h264", "-vc", hardware ? "identity" : "videoconvert ! video/x-raw,format=BGRx",
        "-srgb", "no", "-vs", "fosvideosink", "-as", "fossink", "-md", ABOUT, "-ca", COVER, NULL};
    char *receiver[] = {"fos-miracast", cast->source[0], cast->source[1], hardware ? "hardware" : "plain", NULL};
    posix_spawn_file_actions_t files;
    posix_spawnattr_t how;
    sigset_t none;
    posix_spawn_file_actions_init(&files);
    posix_spawnattr_init(&how);
    sigemptyset(&none);
    posix_spawnattr_setsigmask(&how, &none);
    posix_spawnattr_setflags(&how, POSIX_SPAWN_SETSIGMASK);
    int other = fcntl(shown[1], F_DUPFD_CLOEXEC, CAST_SHOWN + 10), output = fcntl(text, F_DUPFD_CLOEXEC, CAST_SHOWN + 10);
    posix_spawn_file_actions_adddup2(&files, output, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&files, output, STDERR_FILENO);
    posix_spawn_file_actions_adddup2(&files, SCREEN_SOCKET, SCREEN_SOCKET);
    posix_spawn_file_actions_adddup2(&files, other, CAST_SHOWN);
    bool ok = posix_spawn(&cast->child, miracast ? "/usr/bin/fos-miracast" : "/usr/bin/uxplay", &files, &how, miracast ? receiver : arguments, environ) == 0;
    posix_spawn_file_actions_destroy(&files);
    posix_spawnattr_destroy(&how);
    close(other);
    close(text);
    close(output);
    close(shown[1]);
    cast->output = terminal;
    cast->shown = shown[0];
    cast->miracast = miracast;
    fcntl(cast->output, F_SETFL, O_NONBLOCK);
    if (!ok) {
        cast->child = 0;
        cast_stop(cast);
    }
    return ok;
}

/* What is in quotes, or between two words. */
static bool between(const char *line, const char *before, const char *after, char *output, size_t size) {
    const char *start = strstr(line, before), *end;
    if (!start) return false;
    start += strlen(before);
    end = strstr(start, after);
    if (!end) return false;
    snprintf(output, size, "%.*s", (int)(end - start), start);
    return output[0] != '\0';
}

static void cast_line(Cast *cast, const char *line) {
    char value[200];
    if (getenv("FOS_TEST_CAST")) fprintf(stderr, "%s: %s\n", cast->miracast ? "miracast" : "uxplay", line);
    if (cast->miracast) return;
    if (between(line, "ENTER PIN = \"", "\"", value, sizeof(value))) tell("code %s", value);
    else if (strstr(line, "connection request from ")) {
        /* The model in brackets comes last, because a name can have brackets too. */
        const char *start = strstr(line, "connection request from ") + 24, *end = strstr(start, ") with deviceID");
        while (end && end > start && *end != '(') --end;
        if (end && end > start) {
            cast->busy = true;
            tell("name %.*s", (int)(end - start - 1), start);
        }
    } else if (strstr(line, "registered new client")) tell("known");
    else if (strstr(line, "start audio connection") || strstr(line, "changed audio connection")) {
        /* ALAC is music. AAC-ELD belongs to the picture of a screen. */
        if (!strstr(line, "AAC-ELD")) tell("sound 1");
    } else if (strstr(line, "ERROR lost connection")) tell("lost");
}

static void cast_read(Cast *cast) {
    char data[1024];
    ssize_t count;
    while ((count = read(cast->output, data, sizeof(data))) > 0)
        for (ssize_t i = 0; i < count; ++i) {
            if (data[i] != '\n' && data[i] != '\r') {
                if (cast->used + 1 < sizeof(cast->line)) cast->line[cast->used++] = data[i];
                continue;
            }
            cast->line[cast->used] = '\0';
            if (cast->used) cast_line(cast, cast->line);
            cast->used = 0;
        }
}

static bool changed(const char *path, struct timespec *before, off_t *size) {
    struct stat status;
    if (stat(path, &status) != 0) return false;
    bool other = status.st_mtim.tv_sec != before->tv_sec || status.st_mtim.tv_nsec != before->tv_nsec;
    *before = status.st_mtim;
    if (size) *size = status.st_size;
    return other;
}

static void song_read(void) {
    static const char *const names[] = {"Title: ", "Artist: ", "Album: "};
    char values[3][300] = {"", "", ""}, line[600];
    FILE *file = fopen(ABOUT, "re");
    if (!file) return;
    while (fgets(line, sizeof(line), file)) {
        line[strcspn(line, "\r\n")] = '\0';
        for (int i = 0; i < 3; ++i) if (strncmp(line, names[i], strlen(names[i])) == 0) snprintf(values[i], sizeof(values[i]), "%s", line + strlen(names[i]));
    }
    fclose(file);
    tell("song %s\n%s\n%s", values[0], values[1], values[2]);
}

/* The picture of an album is read here and not in FOS, because it comes from outside. */
static bool cover_show(Cast *cast) {
    GError *error = NULL;
    bool ok = false;
    GstElement *pipeline = gst_parse_launch("filesrc location=" COVER " ! decodebin ! videoconvert ! videoscale add-borders=true ! "
        "video/x-raw,format=BGRx,width=640,height=640,pixel-aspect-ratio=1/1 ! appsink name=out sync=false max-buffers=1", &error);
    g_clear_error(&error);
    if (!pipeline) return false;
    GstElement *out = gst_bin_get_by_name(GST_BIN(pipeline), "out");
    gst_element_set_state(pipeline, GST_STATE_PLAYING);
    GstSample *sample = gst_app_sink_try_pull_sample(GST_APP_SINK(out), 2 * GST_SECOND);
    GstMapInfo map;
    const size_t size = COVER_SIZE * COVER_SIZE * 4;
    if (sample && gst_buffer_map(gst_sample_get_buffer(sample), &map, GST_MAP_READ)) {
        int memory = map.size >= size ? memfd_create("fos-cover", MFD_CLOEXEC) : -1;
        if (memory >= 0 && write(memory, map.data, size) == (ssize_t)size) {
            ScreenPlanes planes = {.strides = {COVER_SIZE * 4}};
            int slot = CAST_SINK_SLOTS + (cast->cover_turn ^= 1);
            ok = give(SCREEN_BUFFER, slot, COVER_SIZE, COVER_SIZE, 0x34325258, &planes, sizeof(planes), memory) && give(SCREEN_FRAME, slot, 0, 0, 0, "", 0, -1);
        }
        if (memory >= 0) close(memory);
        gst_buffer_unmap(gst_sample_get_buffer(sample), &map);
    }
    if (sample) gst_sample_unref(sample);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(out);
    gst_object_unref(pipeline);
    return ok;
}

static void cast_music(Cast *cast) {
    if (changed(ABOUT, &cast->song, NULL)) song_read();
    if (!changed(COVER, &cast->cover, &cast->cover_size)) return;
    /* UxPlay leaves a picture of one pixel when there is none. */
    bool shown = cast->cover_size > 200 && cover_show(cast);
    if (shown || cast->has_cover) tell("cover %d", shown);
    cast->has_cover = shown;
}

/* False when FOS has gone. */
static bool cast_hear(Cast *cast) {
    static ScreenPacket packet;
    for (;;) {
        ssize_t size = recv(SCREEN_SOCKET, &packet, sizeof(packet) - 1, MSG_DONTWAIT);
        if (size < 0 && (errno == EAGAIN || errno == EINTR)) return true;
        if (size < (ssize_t)SCREEN_HEAD) return false;
        ((char *)&packet)[size] = '\0';
        if (packet.kind == SCREEN_HELLO) {
            cast->width = packet.a;
            cast->height = packet.b;
            cast->plain = strstr(packet.text, " plain") != NULL;
            give(SCREEN_READY, 0, 0, 0, 0, "", 0, -1);
        } else if (packet.kind == SCREEN_SHOWN && cast->shown >= 0 && packet.a < CAST_SINK_SLOTS) {
            int32_t number = packet.a;
            if (send(cast->shown, &number, sizeof(number), MSG_DONTWAIT | MSG_NOSIGNAL) < 0) continue;
        } else if (packet.kind == SCREEN_DO && strncmp(packet.text, "name ", 5) == 0 && packet.text[5] && packet.text[5] != '-') {
            snprintf(cast->name, sizeof(cast->name), "%.60s", packet.text + 5);
        } else if (packet.kind == SCREEN_DO && strncmp(packet.text, "source ", 7) == 0) {
            if (sscanf(packet.text + 7, "%31s %31s", cast->source[0], cast->source[1]) == 2 && !cast_start(cast, true)) tell("gone");
        } else if (packet.kind == SCREEN_DO && strcmp(packet.text, "end") == 0) {
            return false;
        } else if (packet.kind == SCREEN_DO && (strcmp(packet.text, "stop") == 0 || strcmp(packet.text, "forget") == 0)) {
            cast_stop(cast);
            if (packet.text[0] == 'f') unlink(CLIENTS);
            tell("idle");
            cast->next = 0;
            cast->failures = 0;
        }
    }
}

/* Keep UxPlay running, with the address that the device has now. */
static void cast_keep(Cast *cast) {
    int64_t now = now_ms();
    int status = 0;
    if (cast->child > 0 && waitpid(cast->child, &status, WNOHANG) == cast->child) {
        if (cast->miracast) {
            cast->child = 0;
            cast_stop(cast);
            tell(WIFEXITED(status) && WEXITSTATUS(status) == 0 ? "gone" : "gone failed");
            cast->next = 0;
            return;
        }
        cast->child = 0;
        cast->failures = now - cast->started > 20000 ? 0 : cast->failures + 1;
        cast_stop(cast);
        tell(cast->failures > 4 ? "failed" : "idle");
        cast->next = now + (cast->failures > 4 ? 15000 : 500);
    }
    if (!cast->width || now < cast->next || cast->miracast) return;
    cast->next = now + 3000;
    uint32_t network = network_now();
    if (cast->child > 0 && network == cast->network) return;
    if (!network) {
        cast_stop(cast);
        tell("offline");
        cast->network = 0;
        return;
    }
    cast->network = network;
    if (cast_start(cast, false)) tell("ready");
}

int main(void) {
    Cast cast = {.output = -1, .shown = -1, .name = "FOS TV"};
    signal(SIGPIPE, SIG_IGN);
    gst_init(NULL, NULL);
    for (;;) {
        struct pollfd wait[] = {{.fd = SCREEN_SOCKET, .events = POLLIN}, {.fd = cast.output, .events = POLLIN}};
        poll(wait, 2, 250);
        if (!cast_hear(&cast)) break;
        if (cast.output >= 0) {
            cast_read(&cast);
            cast_music(&cast);
        }
        cast_keep(&cast);
    }
    cast_stop(&cast);
    return 0;
}
