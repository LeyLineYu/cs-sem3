#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/wait.h>
#include <unistd.h>

#define WORKER_N   10
#define BUF_SZ     (1024 * 16)
#define MAX_EVENTS 32

typedef int FD;

// Must be identical to int array[2];
typedef struct {
    FD source; // is read from
    FD sink;   // is written into
} Pipe;

typedef enum {
    FD_ROLE_NONE = 0,
    FD_ROLE_READ,
    FD_ROLE_WRITE
} FdRole;

typedef struct {
    size_t hop;
    FdRole role;
} FdMeta;

typedef struct {
    size_t hop;
    FD read_fd;           // from_child[hop].source
    FD write_fd;          // to_child[hop].sink
    char buf[BUF_SZ];
    size_t head;          // next write index into buf (for read_fd)
    size_t tail;          // next read index from buf (for write_fd)
    size_t count;         // current buffered bytes
    bool read_registered;
    bool write_registered;
    bool src_eof;         // read_fd returned 0
    bool dst_closed;      // write_fd closed (EOF or EPIPE)
    bool fatal_err;
} HopBuffer;

static void worker(int idx, int argc, char* argv[], FD from, FD to);
static bool run_parent_epoll_loop(size_t pair_count, Pipe* from_child, Pipe* to_child);

static bool handle_read_ready(int epfd, HopBuffer* hb);
static bool handle_write_ready(int epfd, HopBuffer* hb);
static bool sync_epoll_interest(int epfd, HopBuffer* hb, FdMeta* read_meta, FdMeta* write_meta);
static void close_read_side(int epfd, HopBuffer* hb);
static void close_write_side(int epfd, HopBuffer* hb);
static void close_all_pipes(Pipe* pipes, size_t count);
static bool hop_fully_done(const HopBuffer* hb);

static bool stream_fd_to_fd(FD src_fd, FD dst_fd);
static bool write_all(FD fd, const char* buf, size_t len);
static bool set_nonblocking(FD fd);

static void ring_init(HopBuffer* hb, size_t hop, FD read_fd, FD write_fd);
static bool ring_full(const HopBuffer* hb);
static bool ring_empty(const HopBuffer* hb);
static size_t ring_write_span(const HopBuffer* hb, char** out_ptr);
static void ring_commit_write(HopBuffer* hb, size_t n);
static size_t ring_read_span(const HopBuffer* hb, const char** out_ptr);
static void ring_commit_read(HopBuffer* hb, size_t n);

int main(int argc, char* argv[]) {
    size_t pair_count = WORKER_N - 1;
    size_t pipe_count = pair_count * 2;

    Pipe* pipes = calloc(pipe_count, sizeof(Pipe));
    if (!pipes) {
        perror("calloc");
        return EXIT_FAILURE;
    }

    for (size_t i = 0; i < pipe_count; i++) {
        if (pipe((int*)&pipes[i]) < 0) {
            perror("pipe");
            close_all_pipes(pipes, i);
            free(pipes);
            return EXIT_FAILURE;
        }
    }

    Pipe* from_child = pipes;
    Pipe* to_child   = pipes + pair_count;

    for (size_t i = 0; i < WORKER_N; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            close_all_pipes(pipes, pipe_count);
            free(pipes);
            return EXIT_FAILURE;
        }

        if (pid == 0) {
            FD from = (i == 0) ? STDIN_FILENO : to_child[i - 1].source;
            FD to   = (i == WORKER_N - 1) ? STDOUT_FILENO : from_child[i].sink;

            for (size_t p = 0; p < pipe_count; p++) {
                if (pipes[p].source != from && pipes[p].source != to) {
                    close(pipes[p].source);
                }
                if (pipes[p].sink != from && pipes[p].sink != to) {
                    close(pipes[p].sink);
                }
            }
            free(pipes);

            worker((int)i, argc, argv, from, to);

            if (from != STDIN_FILENO)  close(from);
            if (to   != STDOUT_FILENO) close(to);
            _exit(EXIT_SUCCESS);
        }
    }

    for (size_t k = 0; k < pair_count; k++) {
        close(from_child[k].sink);
        from_child[k].sink = -1;
        close(to_child[k].source);
        to_child[k].source = -1;
    }

    bool loop_ok = run_parent_epoll_loop(pair_count, from_child, to_child);

    close_all_pipes(pipes, pipe_count);
    free(pipes);

    for (size_t i = 0; i < WORKER_N; i++)
        wait(NULL);

    return loop_ok ? EXIT_SUCCESS : EXIT_FAILURE;
}

static void worker(int idx, int argc, char* argv[], 
                   FD from, FD to) {
    if (idx == 0) { // the one that reads from files
        bool ok = true;
        if (argc <= 1) {
            if (!stream_fd_to_fd(STDIN_FILENO, to))
                ok = false;
        } else {
            for (int a = 1; a < argc; a++) {
                int fd = open(argv[a], O_RDONLY);
                if (fd < 0) {
                    perror(argv[a]);
                    ok = false;
                    continue;
                }

                if (!stream_fd_to_fd(fd, to))
                    ok = false;

                close(fd);
            }
        }
        if (!ok)
            _exit(EXIT_FAILURE);

        return;
    }

    // all other workers
    if (!stream_fd_to_fd(from, to))
        _exit(EXIT_FAILURE);
}

static bool run_parent_epoll_loop(size_t pair_count, 
                                  Pipe* from_child, Pipe* to_child) {
    int epfd = epoll_create1(0);
    if (epfd < 0) {
        perror("epoll_create1");
        return false;
    }

    HopBuffer* hops = calloc(pair_count, sizeof(HopBuffer));
    FdMeta* read_meta = calloc(pair_count, sizeof(FdMeta));
    FdMeta* write_meta = calloc(pair_count, sizeof(FdMeta));
    struct epoll_event* events = calloc(MAX_EVENTS, sizeof(struct epoll_event));
    if (!hops || !read_meta || !write_meta || !events) {
        perror("calloc");
        free(hops); free(read_meta);
        free(write_meta); free(events);
        close(epfd);
        return false;
    }

    for (size_t k = 0; k < pair_count; k++) {
        FD rfd = from_child[k].source;
        FD wfd = to_child[k].sink;
        if (!set_nonblocking(rfd) || !set_nonblocking(wfd)) {
            free(hops); free(read_meta);
            free(write_meta); free(events);
            close(epfd);
            return false;
        }

        ring_init(&hops[k], k, rfd, wfd);
        read_meta[k] = (FdMeta){ .hop = k, .role = FD_ROLE_READ };
        write_meta[k] = (FdMeta){ .hop = k, .role = FD_ROLE_WRITE };

        if (!sync_epoll_interest(epfd, &hops[k], &read_meta[k], &write_meta[k])) {
            free(hops); free(read_meta);
            free(write_meta); free(events);
            close(epfd);
            return false;
        }
    }

    size_t active_hops = pair_count;
    bool ok = true;

    while (active_hops > 0) {
        int nfds = epoll_wait(epfd, events, MAX_EVENTS, -1);
        if (nfds < 0) {
            perror("epoll_wait");
            ok = false;
            break;
        }

        for (int i = 0; i < nfds; i++) {
            const FdMeta* meta = (const FdMeta*)events[i].data.ptr;
            uint32_t ev = events[i].events;
            if (!meta || meta->hop >= pair_count) {
                continue;
            }

            HopBuffer* hb = &hops[meta->hop];

            if (meta->role == FD_ROLE_READ) {
                if (ev & (EPOLLIN | EPOLLHUP | EPOLLERR)) {
                    if (!handle_read_ready(epfd, hb)) {
                        ok = false;
                    }
                }
            } else if (meta->role == FD_ROLE_WRITE) {
                if (ev & (EPOLLERR | EPOLLHUP)) {
                    hb->count = 0;
                    hb->head = 0;
                    hb->tail = 0;
                    close_write_side(epfd, hb);
                } else if (ev & EPOLLOUT) {
                    if (!handle_write_ready(epfd, hb)) {
                        ok = false;
                    }
                }
            }
        }

        // Propagate EOF / close write end once upstream is at EOF and buffer is drained
        active_hops = 0;
        for (size_t k = 0; k < pair_count; k++) {
            HopBuffer* hb = &hops[k];
            if ((hb->src_eof || hb->read_fd < 0) && ring_empty(hb) && !hb->dst_closed) {
                close_write_side(epfd, hb);
            }
            if (!sync_epoll_interest(epfd, hb, &read_meta[k], &write_meta[k])) {
                ok = false;
            }
            if (!hop_fully_done(hb) && !hb->fatal_err) {
                active_hops++;
            }
        }

        if (!ok) {
            break;
        }
    }

    for (size_t k = 0; k < pair_count; k++) {
        close_read_side(epfd, &hops[k]);
        close_write_side(epfd, &hops[k]);
        from_child[k].source = -1;
        to_child[k].sink = -1;
    }

    free(hops); free(read_meta);
    free(write_meta); free(events);
    close(epfd);
    return ok;
}

static bool handle_read_ready(int epfd, HopBuffer* hb) {
    while (!ring_full(hb) && !hb->src_eof) {
        char* dst = NULL;
        size_t span = ring_write_span(hb, &dst);
        if (span == 0) {
            break;
        }

        ssize_t n = read(hb->read_fd, dst, span);
        if (n > 0) {
            ring_commit_write(hb, (size_t)n);
        } else if (n == 0) {
            hb->src_eof = true;
            close_read_side(epfd, hb);
            break;
        } else {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            perror("read from worker pipe");
            hb->fatal_err = true;
            close_read_side(epfd, hb);
            return false;
        }
    }
    return true;
}

static bool handle_write_ready(int epfd, HopBuffer* hb) {
    while (!ring_empty(hb) && !hb->dst_closed) {
        const char* src = NULL;
        size_t span = ring_read_span(hb, &src);
        if (span == 0) {
            break;
        }

        ssize_t n = write(hb->write_fd, src, span);
        if (n > 0) {
            ring_commit_read(hb, (size_t)n);
        } else if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            if (errno == EPIPE) {
                // Downstream worker closed its read end early; drain/drop local buffer
                hb->count = 0;
                hb->head = 0;
                hb->tail = 0;
                close_write_side(epfd, hb);
                break;
            }
            perror("write to worker pipe");
            hb->fatal_err = true;
            close_write_side(epfd, hb);
            return false;
        }
    }
    return true;
}

static bool sync_epoll_interest(int epfd, HopBuffer* hb, FdMeta* read_meta, FdMeta* write_meta) {
    // 1. Read end: arm EPOLLIN only if source not at EOF and ring has space
    bool want_read = !hb->src_eof && !ring_full(hb) && (hb->read_fd >= 0);
    if (want_read && !hb->read_registered) {
        struct epoll_event ev = {
            .events = EPOLLIN,
            .data.ptr = read_meta
        };
        if (epoll_ctl(epfd, EPOLL_CTL_ADD, hb->read_fd, &ev) < 0) {
            perror("epoll_ctl(ADD read)");
            return false;
        }
        hb->read_registered = true;
    } else if (!want_read && hb->read_registered) {
        if (epoll_ctl(epfd, EPOLL_CTL_DEL, hb->read_fd, NULL) < 0 && errno != EBADF) {
            perror("epoll_ctl(DEL read)");
            return false;
        }
        hb->read_registered = false;
    }

    // 2. Write end: arm EPOLLOUT only when there is buffered data to flush
    bool want_write = !hb->dst_closed && !ring_empty(hb) && (hb->write_fd >= 0);
    if (want_write && !hb->write_registered) {
        struct epoll_event ev = {
            .events = EPOLLOUT,
            .data.ptr = write_meta
        };
        if (epoll_ctl(epfd, EPOLL_CTL_ADD, hb->write_fd, &ev) < 0) {
            perror("epoll_ctl(ADD write)");
            return false;
        }
        hb->write_registered = true;
    } else if (!want_write && hb->write_registered) {
        if (epoll_ctl(epfd, EPOLL_CTL_DEL, hb->write_fd, NULL) < 0 && errno != EBADF) {
            perror("epoll_ctl(DEL write)");
            return false;
        }
        hb->write_registered = false;
    }

    return true;
}

static void close_read_side(int epfd, HopBuffer* hb) {
    if (hb->read_registered && hb->read_fd >= 0) {
        epoll_ctl(epfd, EPOLL_CTL_DEL, hb->read_fd, NULL);
        hb->read_registered = false;
    }
    if (hb->read_fd >= 0) {
        close(hb->read_fd);
        hb->read_fd = -1;
    }
}

static void close_write_side(int epfd, HopBuffer* hb) {
    if (hb->write_registered && hb->write_fd >= 0) {
        epoll_ctl(epfd, EPOLL_CTL_DEL, hb->write_fd, NULL);
        hb->write_registered = false;
    }
    if (hb->write_fd >= 0) {
        close(hb->write_fd);
        hb->write_fd = -1;
    }
    hb->dst_closed = true;
}

static void close_all_pipes(Pipe* pipes, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (pipes[i].source >= 0) close(pipes[i].source);
        if (pipes[i].sink >= 0)   close(pipes[i].sink);
    }
}

static bool hop_fully_done(const HopBuffer* hb) {
    return (hb->src_eof || hb->read_fd < 0) && ring_empty(hb) && hb->dst_closed;
}

static bool stream_fd_to_fd(FD src_fd, FD dst_fd) {
    char buf[4096];
    for (;;) {
        ssize_t n = read(src_fd, buf, sizeof(buf));
        if (n > 0) {
            if (!write_all(dst_fd, buf, (size_t)n)) {
                return false;
            }
        } else if (n == 0) {
            return true; // clean EOF
        } else {
            if (errno == EINTR) {
                continue;
            }
            perror("worker read");
            return false;
        }
    }
}

static bool write_all(FD fd, const char* buf, size_t len) {
    size_t total = 0;
    while (total < len) {
        ssize_t n = write(fd, buf + total, len - total);
        if (n > 0) {
            total += (size_t)n;
        } else if (n < 0) {
            perror("worker write");
            return false;
        }
    }
    return true;
}

static bool set_nonblocking(FD fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        perror("fcntl(F_GETFL)");
        return false;
    }
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        perror("fcntl(F_SETFL)");
        return false;
    }
    return true;
}

static void ring_init(HopBuffer* hb, size_t hop, FD read_fd, FD write_fd) {
    memset(hb, 0, sizeof(*hb));
    hb->hop = hop;
    hb->read_fd = read_fd;
    hb->write_fd = write_fd;
}

static bool ring_full(const HopBuffer* hb) {
    return hb->count == BUF_SZ;
}

static bool ring_empty(const HopBuffer* hb) {
    return hb->count == 0;
}

// Contiguous slice available for writing from read_fd
static size_t ring_write_span(const HopBuffer* hb, char** out_ptr) {
    if (ring_full(hb)) {
        *out_ptr = NULL;
        return 0;
    }
    *out_ptr = (char*)hb->buf + hb->head;
    if (hb->head >= hb->tail) {
        return BUF_SZ - hb->head;
    }
    return hb->tail - hb->head;
}

static void ring_commit_write(HopBuffer* hb, size_t n) {
    hb->head = (hb->head + n) % BUF_SZ;
    hb->count += n;
}

// Contiguous slice available for reading into write_fd
static size_t ring_read_span(const HopBuffer* hb, const char** out_ptr) {
    if (ring_empty(hb)) {
        *out_ptr = NULL;
        return 0;
    }
    *out_ptr = hb->buf + hb->tail;
    if (hb->tail < hb->head) {
        return hb->head - hb->tail;
    }
    return BUF_SZ - hb->tail;
}

static void ring_commit_read(HopBuffer* hb, size_t n) {
    hb->tail = (hb->tail + n) % BUF_SZ;
    hb->count -= n;
}
