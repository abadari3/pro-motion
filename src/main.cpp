#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <strings.h>
#include <alsa/asoundlib.h>
#include <pthread.h>
#include <sched.h>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>

#include "index_html.h"

// --- SHA1 (public domain, Steve Reid) ---

struct SHA1 {
    uint32_t state[5] = {0x67452301,0xEFCDAB89,0x98BADCFE,0x10325476,0xC3D2E1F0};
    uint32_t count[2] = {};
    uint8_t  buf[64]  = {};

    static uint32_t rol(uint32_t v, int n) { return (v << n) | (v >> (32-n)); }

    void transform(const uint8_t* blk) {
        uint32_t w[80], a=state[0], b=state[1], c=state[2], d=state[3], e=state[4];
        for (int i=0;  i<16; i++)
            w[i] = (uint32_t)blk[i*4]<<24|(uint32_t)blk[i*4+1]<<16|
                   (uint32_t)blk[i*4+2]<<8|(uint32_t)blk[i*4+3];
        for (int i=16; i<80; i++)
            w[i] = rol(w[i-3]^w[i-8]^w[i-14]^w[i-16], 1);
        for (int i=0; i<80; i++) {
            uint32_t f, k;
            if      (i<20) { f=(b&c)|((~b)&d); k=0x5A827999; }
            else if (i<40) { f=b^c^d;            k=0x6ED9EBA1; }
            else if (i<60) { f=(b&c)|(b&d)|(c&d);k=0x8F1BBCDC; }
            else           { f=b^c^d;            k=0xCA62C1D6; }
            uint32_t t=rol(a,5)+f+e+k+w[i]; e=d; d=c; c=rol(b,30); b=a; a=t;
        }
        state[0]+=a; state[1]+=b; state[2]+=c; state[3]+=d; state[4]+=e;
    }

    void update(const uint8_t* data, size_t len) {
        uint32_t j = (count[0]>>3) & 63;
        count[0] += (uint32_t)(len<<3);
        if (count[0] < (uint32_t)(len<<3)) count[1]++;
        count[1] += (uint32_t)(len>>29);
        size_t i = 0;
        if (j+len >= 64) {
            memcpy(&buf[j], data, 64-j);
            transform(buf);
            for (i=64-j; i+63<len; i+=64) transform(&data[i]);
            j = 0;
        }
        memcpy(&buf[j], &data[i], len-i);
    }

    void final(uint8_t digest[20]) {
        uint8_t fc[8];
        for (int i=0; i<8; i++) fc[i]=(uint8_t)(count[(i>=4?0:1)]>>((3-(i&3))*8));
        uint8_t c=0x80; update(&c,1);
        c=0; while ((count[0]&504)!=448) update(&c,1);
        update(fc,8);
        for (int i=0; i<20; i++) digest[i]=(uint8_t)(state[i>>2]>>((3-(i&3))*8));
    }
};

// --- Base64 ---

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static std::string base64(const uint8_t* in, size_t len) {
    std::string out;
    for (size_t i=0; i<len; i+=3) {
        uint32_t v = (uint32_t)in[i]<<16;
        if (i+1<len) v|=(uint32_t)in[i+1]<<8;
        if (i+2<len) v|=in[i+2];
        out+=B64[(v>>18)&63]; out+=B64[(v>>12)&63];
        out+=(i+1<len)?B64[(v>>6)&63]:'=';
        out+=(i+2<len)?B64[v&63]:'=';
    }
    return out;
}

// --- WebSocket ---

static std::string ws_accept_key(std::string_view key) {
    std::string input{key};
    input += "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    SHA1 sha;
    sha.update((const uint8_t*)input.data(), input.size());
    uint8_t digest[20];
    sha.final(digest);
    return base64(digest, 20);
}

static void serve_index_html(int fd) {
    constexpr size_t HTML_LEN = sizeof(INDEX_HTML) - 1;
    char hdr[256];
    int hdr_len = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n\r\n",
        HTML_LEN);
    iovec iov[2] = {
        {hdr, (size_t)hdr_len},
        {(void*)INDEX_HTML, HTML_LEN},
    };
    (void)writev(fd, iov, 2);
}

// Returns true if the request was a valid WebSocket upgrade and the connection
// should be kept open for streaming. Otherwise serves index.html (or 400) and
// returns false so the caller can close the socket.
static bool ws_handshake(int fd) {
    char buf[4096];
    size_t total = 0;
    while (total < sizeof(buf) - 1) {
        ssize_t n = read(fd, buf + total, sizeof(buf) - 1 - total);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        total += n;
        buf[total] = '\0';
        if (strstr(buf, "\r\n\r\n")) break;
    }

    if (total >= sizeof(buf) - 1) return false;

    auto value = [&](const char* name) -> const char* {
        const char* p = strcasestr(buf, name);
        if (!p) return nullptr;
        p += strlen(name);
        while (*p == ' ' || *p == '\t') p++;
        return p;
    };

    auto contains = [&](const char* name, const char* needle) -> bool {
        const char* v = value(name);
        if (!v) return false;
        const char* end = v;
        while (*end && *end != '\r' && *end != '\n') end++;
        size_t vlen = (size_t)(end - v);
        size_t nlen = strlen(needle);
        for (size_t i = 0; i + nlen <= vlen; i++) {
            if (strncasecmp(v + i, needle, nlen) == 0) return true;
        }
        return false;
    };

    auto starts_with = [&](const char* name, const char* expected) -> bool {
        const char* v = value(name);
        if (!v) return false;
        return strncasecmp(v, expected, strlen(expected)) == 0;
    };

    const char* key = value("Sec-WebSocket-Key:");

    // No WebSocket key: treat as a plain HTTP request, serve the page.
    if (!key) { serve_index_html(fd); return false; }

    auto reject = [&]() {
        const char* msg = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n";
        (void)write(fd, msg, strlen(msg));
        return false;
    };

    if (!contains("Upgrade:", "websocket")) return reject();
    if (!contains("Connection:", "Upgrade")) return reject();
    if (!starts_with("Sec-WebSocket-Version:", "13")) return reject();

    const char* e = key;
    while (*e && *e != '\r' && *e != '\n' && *e != ' ' && *e != '\t') e++;

    std::string accept = ws_accept_key(std::string_view(key, e - key));
    std::string resp =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
    return write(fd, resp.data(), resp.size()) > 0;
}

static size_t ws_frame_header(uint8_t* out, uint64_t payload_len) {
    out[0] = 0x82; // FIN + binary opcode
    if (payload_len <= 125) {
        out[1] = (uint8_t)payload_len;
        return 2;
    } else if (payload_len <= 0xFFFF) {
        out[1] = 126;
        out[2] = (payload_len>>8)&0xFF;
        out[3] =  payload_len    &0xFF;
        return 4;
    } else {
        out[1] = 127;
        for (int i=0; i<8; i++) out[2+i]=(payload_len>>(56-i*8))&0xFF;
        return 10;
    }
}

// --- Multiplexed sender (video + audio share one socket) ---
//
// Wire format per WS message: [1 byte type][payload]
//   type 0x00 = MJPEG frame
//   type 0x01 = PCM s16le mono @ 48kHz

struct ClientWriter {
    // Keep fd and mutex in separate cache lines so the audio thread reading fd
    // doesn't bounce the line that the video thread is writing while holding mu.
    alignas(64) int        fd;
    alignas(64) std::mutex mu;

    bool send(uint8_t type, const void* data, size_t len) {
        uint8_t hdr[16];
        size_t  ws_len = ws_frame_header(hdr, 1 + len);
        hdr[ws_len] = type;
        iovec iov[2] = {
            {hdr, ws_len + 1},
            {const_cast<void*>(data), len},
        };
        std::lock_guard<std::mutex> lock(mu);
        return writev(fd, iov, 2) > 0;
    }
};

// --- Camera ---

struct Camera {
    int    fd        = -1;
    void*  mmap_ptr  = MAP_FAILED;
    size_t mmap_len  = 0;
    bool   streaming = false;

    void cleanup() {
        if (streaming) {
            v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            ioctl(fd, VIDIOC_STREAMOFF, &type);
            streaming = false;
        }
        if (mmap_ptr != MAP_FAILED) { munmap(mmap_ptr, mmap_len); mmap_ptr = MAP_FAILED; }
        if (fd >= 0)                { close(fd);                  fd = -1;               }
    }

    [[noreturn]] void die(const char* msg) {
        perror(msg);
        cleanup();
        exit(1);
    }

    Camera(const char* dev, int w, int h) {
        fd = open(dev, O_RDWR);
        if (fd < 0) die("open");

        v4l2_format fmt{};
        fmt.type                = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        fmt.fmt.pix.width       = (uint32_t)w;
        fmt.fmt.pix.height      = (uint32_t)h;
        fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;
        fmt.fmt.pix.field       = V4L2_FIELD_NONE;
        if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) die("VIDIOC_S_FMT");

        // 1 buffer = always dequeue the freshest frame
        v4l2_requestbuffers req{};
        req.count  = 1;
        req.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        req.memory = V4L2_MEMORY_MMAP;
        if (ioctl(fd, VIDIOC_REQBUFS, &req) < 0) die("VIDIOC_REQBUFS");

        v4l2_buffer vbuf{};
        vbuf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        vbuf.memory = V4L2_MEMORY_MMAP;
        vbuf.index  = 0;
        if (ioctl(fd, VIDIOC_QUERYBUF, &vbuf) < 0) die("VIDIOC_QUERYBUF");

        mmap_len = vbuf.length;
        mmap_ptr = mmap(nullptr, vbuf.length, PROT_READ|PROT_WRITE, MAP_SHARED, fd, vbuf.m.offset);
        if (mmap_ptr == MAP_FAILED) die("mmap");

        v4l2_buffer qbuf{};
        qbuf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        qbuf.memory = V4L2_MEMORY_MMAP;
        qbuf.index  = 0;
        if (ioctl(fd, VIDIOC_QBUF, &qbuf) < 0) die("VIDIOC_QBUF");

        v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (ioctl(fd, VIDIOC_STREAMON, &type) < 0) die("VIDIOC_STREAMON");
        streaming = true;
    }

    ~Camera() { cleanup(); }

    // Returns false if the client is gone or the camera failed.
    bool send_frame(ClientWriter& w) {
        pollfd pfds[2] = {
            {fd,   POLLIN, 0},
            {w.fd, POLLIN, 0},
        };
        int pr = poll(pfds, 2, 2000);
        if (pr < 0)  return errno == EINTR;
        if (pr == 0) return true; // timeout, keep going

        // Drain client side: detect Close opcode or EOF so we don't depend on writev failing.
        if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            uint8_t cbuf[256];
            ssize_t cn = recv(w.fd, cbuf, sizeof(cbuf), MSG_DONTWAIT);
            if (cn <= 0) return false;
            if ((cbuf[0] & 0x0F) == 0x8) return false; // Close
        }

        if (!(pfds[0].revents & POLLIN)) return true;

        v4l2_buffer vbuf{};
        vbuf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        vbuf.memory = V4L2_MEMORY_MMAP;
        if (ioctl(fd, VIDIOC_DQBUF, &vbuf) < 0) { perror("VIDIOC_DQBUF"); return false; }

        bool ok = w.send(0x00, mmap_ptr, vbuf.bytesused);

        // Re-queue immediately so the camera keeps capturing.
        v4l2_buffer qbuf{};
        qbuf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        qbuf.memory = V4L2_MEMORY_MMAP;
        qbuf.index  = 0;
        ioctl(fd, VIDIOC_QBUF, &qbuf);

        return ok;
    }
};

// --- Audio (ALSA capture) ---

struct Audio {
    snd_pcm_t* pcm = nullptr;
    static constexpr unsigned       RATE   = 48000;
    static constexpr snd_pcm_uframes_t PERIOD = 480; // 10ms

    bool try_open(const char* device) {
        if (snd_pcm_open(&pcm, device, SND_PCM_STREAM_CAPTURE, 0) < 0) {
            pcm = nullptr;
            return false;
        }
        snd_pcm_hw_params_t* params;
        snd_pcm_hw_params_alloca(&params);
        snd_pcm_hw_params_any(pcm, params);
        snd_pcm_hw_params_set_access(pcm, params, SND_PCM_ACCESS_RW_INTERLEAVED);
        snd_pcm_hw_params_set_format(pcm, params, SND_PCM_FORMAT_S16_LE);
        snd_pcm_hw_params_set_channels(pcm, params, 1);
        unsigned int rate = RATE;
        snd_pcm_hw_params_set_rate_near(pcm, params, &rate, nullptr);
        snd_pcm_uframes_t period = PERIOD;
        snd_pcm_hw_params_set_period_size_near(pcm, params, &period, nullptr);
        if (snd_pcm_hw_params(pcm, params) < 0 || rate != RATE) {
            snd_pcm_close(pcm);
            pcm = nullptr;
            return false;
        }
        printf("audio: %s @ %u Hz\n", device, rate);
        return true;
    }

    bool open() {
        if (const char* env = getenv("AUDIO_DEVICE")) {
            if (try_open(env)) return true;
        }
        // Auto-detect: scan ALSA cards for a USB capture device (the webcam).
        int card = -1;
        while (snd_card_next(&card) == 0 && card >= 0) {
            char* name = nullptr;
            if (snd_card_get_name(card, &name) == 0 && name) {
                bool match = strstr(name, "USB") || strstr(name, "Webcam") || strstr(name, "C270");
                free(name);
                if (match) {
                    char dev[32];
                    snprintf(dev, sizeof(dev), "plughw:%d,0", card);
                    if (try_open(dev)) return true;
                }
            }
        }
        return false;
    }

    ~Audio() { if (pcm) snd_pcm_close(pcm); }

    void run(ClientWriter& w, std::stop_token st) {
        if (!pcm) return;

        // Real-time priority: keep CFS from preempting the audio loop mid-period
        // and inducing 1–10ms jitter spikes that show up as audible glitches.
        sched_param sp{};
        sp.sched_priority = 50;
        if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0) {
            // Non-fatal: needs CAP_SYS_NICE or root. Falls back to normal scheduling.
            fprintf(stderr, "audio: SCHED_FIFO unavailable (run with sudo for lowest jitter)\n");
        }

        snd_pcm_prepare(pcm);
        int16_t buf[PERIOD];
        while (!st.stop_requested()) {
            snd_pcm_sframes_t n = snd_pcm_readi(pcm, buf, PERIOD);
            if (n < 0) {
                if (snd_pcm_recover(pcm, n, 1) < 0) break;
                continue;
            }
            if (!w.send(0x01, buf, (size_t)n * sizeof(int16_t))) break;
        }
        snd_pcm_drop(pcm);
    }
};

// --- Main ---

static volatile sig_atomic_t running = 1;
static void on_signal(int) { running = 0; }

int main() {
    signal(SIGPIPE, SIG_IGN);

    struct sigaction sa{};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; // no SA_RESTART, so accept()/poll() return EINTR on signal
    sigaction(SIGINT,  &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    Camera cam("/dev/video0", 1280, 960);

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port        = htons(8765);
    if (bind(srv, (sockaddr*)&addr, sizeof(addr)) < 0) { perror("bind"); return 1; }
    listen(srv, 1);

    printf("streaming on :8765\n");

    while (running) {
        int client = accept(srv, nullptr, nullptr);
        if (client < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            continue;
        }

        // Cap blocking sends so a stalled client gets reaped instead of starving capture.
        timeval tv{};
        tv.tv_sec  = 5;
        tv.tv_usec = 0;
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        if (!ws_handshake(client)) { close(client); continue; }
        printf("client connected\n");

        ClientWriter writer{client};
        Audio audio;
        std::jthread audio_thread;
        if (audio.open()) {
            audio_thread = std::jthread([&](std::stop_token st) { audio.run(writer, st); });
        } else {
            printf("audio: no capture device found, video only\n");
        }

        while (running && cam.send_frame(writer)) {}
        audio_thread.request_stop();   // jthread's destructor joins automatically

        printf("client disconnected\n");
        close(client);
    }

    close(srv);
    return 0;
}
