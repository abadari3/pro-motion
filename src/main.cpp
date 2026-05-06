#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <netinet/in.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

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

static bool ws_handshake(int fd) {
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof(buf)-1);
    if (n <= 0) return false;
    buf[n] = '\0';

    const char* p = strcasestr(buf, "Sec-WebSocket-Key:");
    if (!p) return false;
    p += 18;
    while (*p == ' ') p++;
    const char* e = p;
    while (*e && *e != '\r' && *e != '\n') e++;

    std::string accept = ws_accept_key(std::string_view(p, e-p));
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

// --- Camera ---

struct Camera {
    int    fd;
    void*  mmap_ptr;
    size_t mmap_len;

    Camera(const char* dev, int w, int h) {
        fd = open(dev, O_RDWR);
        if (fd < 0) { perror("open"); exit(1); }

        v4l2_format fmt{};
        fmt.type                = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        fmt.fmt.pix.width       = (uint32_t)w;
        fmt.fmt.pix.height      = (uint32_t)h;
        fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;
        fmt.fmt.pix.field       = V4L2_FIELD_NONE;
        if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) { perror("VIDIOC_S_FMT"); exit(1); }

        // 1 buffer = always dequeue the freshest frame
        v4l2_requestbuffers req{};
        req.count  = 1;
        req.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        req.memory = V4L2_MEMORY_MMAP;
        if (ioctl(fd, VIDIOC_REQBUFS, &req) < 0) { perror("VIDIOC_REQBUFS"); exit(1); }

        v4l2_buffer vbuf{};
        vbuf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        vbuf.memory = V4L2_MEMORY_MMAP;
        vbuf.index  = 0;
        if (ioctl(fd, VIDIOC_QUERYBUF, &vbuf) < 0) { perror("VIDIOC_QUERYBUF"); exit(1); }

        mmap_len = vbuf.length;
        mmap_ptr = mmap(nullptr, vbuf.length, PROT_READ|PROT_WRITE, MAP_SHARED, fd, vbuf.m.offset);
        if (mmap_ptr == MAP_FAILED) { perror("mmap"); exit(1); }

        v4l2_buffer qbuf{};
        qbuf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        qbuf.memory = V4L2_MEMORY_MMAP;
        qbuf.index  = 0;
        if (ioctl(fd, VIDIOC_QBUF, &qbuf) < 0) { perror("VIDIOC_QBUF"); exit(1); }

        v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (ioctl(fd, VIDIOC_STREAMON, &type) < 0) { perror("VIDIOC_STREAMON"); exit(1); }
    }

    ~Camera() {
        v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(fd, VIDIOC_STREAMOFF, &type);
        munmap(mmap_ptr, mmap_len);
        close(fd);
    }

    // Returns false if client socket is broken
    bool send_frame(int client_fd) {
        pollfd pfd{fd, POLLIN, 0};
        if (poll(&pfd, 1, 2000) <= 0) return true;

        v4l2_buffer vbuf{};
        vbuf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        vbuf.memory = V4L2_MEMORY_MMAP;
        if (ioctl(fd, VIDIOC_DQBUF, &vbuf) < 0) { perror("VIDIOC_DQBUF"); return false; }

        // WebSocket header covering the MJPEG payload length
        uint8_t ws_hdr[10];
        size_t  hdr_len = ws_frame_header(ws_hdr, vbuf.bytesused);

        // Zero-copy scatter-gather: ws header | V4L2 mmap buffer
        iovec iov[2] = {
            {ws_hdr,   hdr_len},
            {mmap_ptr, vbuf.bytesused},
        };
        ssize_t sent = writev(client_fd, iov, 2);

        // Return buffer to driver immediately
        v4l2_buffer qbuf{};
        qbuf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        qbuf.memory = V4L2_MEMORY_MMAP;
        qbuf.index  = 0;
        ioctl(fd, VIDIOC_QBUF, &qbuf);

        return sent > 0;
    }
};

// --- Main ---

int main() {
    signal(SIGPIPE, SIG_IGN);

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

    while (true) {
        int client = accept(srv, nullptr, nullptr);
        if (client < 0) continue;

        if (!ws_handshake(client)) { close(client); continue; }
        printf("client connected\n");

        while (cam.send_frame(client));

        printf("client disconnected\n");
        close(client);
    }
}
