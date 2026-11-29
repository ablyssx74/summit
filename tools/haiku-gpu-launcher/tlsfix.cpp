// libsummit_tlsfix.so: a workaround for Summit's web process crashing at start-up on Haiku with a GPU driver.
//
// What was seen: worker threads that Mesa starts (NVK's queue thread, Zink's zfq/zcfq/gdrv threads) crashed with a jump to address 0
// inside pthread_once(): Mesa's util_call_once_data_slow() stores a function in a thread_local variable and, a moment later, the
// once-callback reads it back in the same thread, and got zeros. The main thread never failed.
//
// The workaround: every thread the process starts first touches thread-local data of its own twice, before it runs its routine. With
// that, none of those crashes happen (WebGL 1 and 2 run on the GPU through Zink and NVK). Why the second touch matters is not proven;
// Haiku's runtime_loader (src/system/runtime_loader/elf_tls.cpp) keeps a generation counter per thread that starts at 0, which is the
// prime suspect.
//
// A second workaround, for Haiku itself: some builds (seen on hrev60493; not on hrev60419) report MSG_CTRUNC, "control data
// lost", for every Unix socket message that carries no descriptor. WebKit takes that for a broken connection, its web and
// network processes quit, and every page "crashed". The library first tries a message of its own: only where the system
// does this is the flag taken off, and only when the caller had room for descriptors and none came. On a system without
// the fault (RenkuOS, other Haiku builds) recvmsg() is passed through as it is.
//
// Use it with LD_PRELOAD (the "Summit GPU" launcher does). It changes nothing else.
#include <errno.h>
#include <pthread.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

static thread_local volatile int tlsfix_touch;

struct Start {
    void *(*fn)(void *);
    void *arg;
};

static void *trampoline(void *p)
{
    Start s = *(Start *)p;
    free(p);
    tlsfix_touch = 1;                     // the first access makes the thread's vector of thread-local blocks
    tlsfix_touch = tlsfix_touch + 1;      // the second brings the thread's generation counter up to date
    return s.fn(s.arg);
}

extern "C" int pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*fn)(void *), void *arg)
{
    typedef int (*create_fn)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
    static create_fn real;

    if (real == NULL)
        real = (create_fn)dlsym(RTLD_NEXT, "pthread_create");
    Start *s = (Start *)malloc(sizeof(Start));
    if (s == NULL)
        return real(thread, attr, fn, arg);
    s->fn = fn;
    s->arg = arg;
    return real(thread, attr, trampoline, s);
}

typedef ssize_t (*recvmsg_fn)(int, struct msghdr *, int);

// whether this system flags a message without descriptors as having lost control data: tried once, on a pair of its own
static bool reports_false_truncation(recvmsg_fn real)
{
    const int saved = errno;
    bool faulty = false;
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, ends) == 0) {
        char byte = 0;
        if (send(ends[0], &byte, 1, MSG_NOSIGNAL) == 1) {
            char control[CMSG_SPACE(sizeof(int) * 4)];
            struct iovec data = { &byte, 1 };
            struct msghdr message;
            memset(&message, 0, sizeof(message));
            message.msg_iov = &data;
            message.msg_iovlen = 1;
            message.msg_control = control;
            message.msg_controllen = sizeof(control);
            faulty = real(ends[1], &message, MSG_DONTWAIT) == 1 && message.msg_controllen == 0
                && (message.msg_flags & MSG_CTRUNC) != 0;
        }
        close(ends[0]);
        close(ends[1]);
    }
    errno = saved;
    return faulty;
}

extern "C" ssize_t recvmsg(int socket, struct msghdr *message, int flags)
{
    static const recvmsg_fn real = (recvmsg_fn)dlsym(RTLD_NEXT, "recvmsg");
    static const bool faulty = reports_false_truncation(real);

    const size_t room = faulty && message != NULL ? message->msg_controllen : 0;
    const ssize_t result = real(socket, message, flags);
    if (result >= 0 && room >= CMSG_SPACE(sizeof(int) * 4) && message->msg_controllen == 0)
        message->msg_flags &= ~MSG_CTRUNC;
    return result;
}
