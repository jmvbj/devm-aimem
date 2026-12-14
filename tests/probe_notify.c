/*
 * D6 feasibility probe: deliver an asynchronous pressure pulse from a resource manager to a client.
 *   probe_notify server          -> attaches /dev/aimem_notify_probe
 *   probe_notify client          -> registers a pulse, hands it to the server, waits for it
 * The server stores (rcvid, sigevent) from the client's devctl and, 1 s later, from a timer
 * pulse (i.e. outside the client's request context), calls MsgDeliverEvent().
 */
#define _QNX_SOURCE
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>

#define PATH "/dev/aimem_notify_probe"
#define DCMD_REG __DIOT(_DCMD_MISC, 0x90, struct sigevent)
#define PULSE_CODE_PRESSURE (_PULSE_CODE_MINAVAIL + 1)
#define PULSE_CODE_TIMER    (_PULSE_CODE_MINAVAIL + 2)

static rcvid_t g_rcvid = 0;
static struct sigevent g_ev;
static int g_have = 0;
static timer_t g_timer;

static void *deliver_later(void *arg) {
    (void)arg;
    sleep(1); /* simulate: revoke decision happens later, in another client's request */
    int rc = MsgDeliverEvent(g_rcvid, &g_ev);
    printf("[server] thread MsgDeliverEvent rc=%d errno=%d(%s)\n", rc, rc == -1 ? errno : 0,
           rc == -1 ? strerror(errno) : "-");
    return NULL;
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, void *ocb) {
    int st = iofunc_devctl_default(ctp, msg, (iofunc_ocb_t *)ocb);
    if (st != _RESMGR_DEFAULT) return st;
    if ((unsigned)msg->i.dcmd != (unsigned)DCMD_REG) return ENOSYS;
    struct sigevent *ev = (struct sigevent *)_DEVCTL_DATA(msg->i);
    int v = MsgVerifyEvent(ctp->rcvid, ev);
    printf("[server] got event from pid=%d rcvid=0x%llx MsgVerifyEvent=%d errno=%d\n", (int)ctp->info.pid,
           (unsigned long long)ctp->rcvid, v, v == -1 ? errno : 0);
    g_ev = *ev;
    g_rcvid = ctp->rcvid;
    g_have = 1;
    pthread_t th;
    pthread_create(&th, NULL, deliver_later, NULL);
    pthread_detach(th);
    memset(&msg->o, 0, sizeof(msg->o));
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o));
}

static int on_timer(message_context_t *ctp, int code, unsigned flags, void *handle) {
    (void)ctp; (void)code; (void)flags; (void)handle;
    if (!g_have) return 0;
    int rc = MsgDeliverEvent(g_rcvid, &g_ev);
    printf("[server] timer fired, MsgDeliverEvent rc=%d errno=%d(%s)\n", rc, rc == -1 ? errno : 0,
           rc == -1 ? strerror(errno) : "-");
    fflush(stdout);
    return 0;
}

static int run_server(void) {
    dispatch_t *dpp = dispatch_create();
    resmgr_attr_t ra;
    memset(&ra, 0, sizeof(ra));
    ra.nparts_max = 1;
    ra.msg_max_size = 2048;
    static resmgr_connect_funcs_t cf;
    static resmgr_io_funcs_t iof;
    static iofunc_attr_t attr;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cf, _RESMGR_IO_NFUNCS, &iof);
    iof.devctl = io_devctl;
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
    if (resmgr_attach(dpp, &ra, PATH, _FTYPE_ANY, 0, &cf, &iof, &attr) == -1) { perror("attach"); return 1; }
    int code = pulse_attach(dpp, MSG_FLAG_ALLOC_PULSE, PULSE_CODE_TIMER, on_timer, NULL);
    int coid = message_connect(dpp, MSG_FLAG_SIDE_CHANNEL);
    struct sigevent tev;
    SIGEV_PULSE_INIT(&tev, coid, SIGEV_PULSE_PRIO_INHERIT, code, 0);
    if (timer_create(CLOCK_MONOTONIC, &tev, &g_timer) != 0) { perror("timer_create"); return 1; }
    printf("[server] ready at %s\n", PATH);
    fflush(stdout);
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if ((ctp = dispatch_block(ctp)) == NULL) break;
        dispatch_handler(ctp);
    }
    return 0;
}

static int run_client(void) {
    int fd = open(PATH, O_RDWR);
    if (fd < 0) { perror("open"); return 1; }
    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    int self = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, self, SIGEV_PULSE_PRIO_INHERIT, PULSE_CODE_PRESSURE, 0x1234);
    /* QNX 8.0: the event must be registered so that a server is allowed to deliver it */
    int r = MsgRegisterEvent(&ev, fd);
    printf("[client] MsgRegisterEvent(coid=fd) rc=%d errno=%d(%s)\n", r, r == -1 ? errno : 0, r == -1 ? strerror(errno) : "-");
    int rc = devctl(fd, DCMD_REG, &ev, sizeof(ev), NULL);
    printf("[client] devctl REG rc=%d\n", rc);
    struct _pulse p;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    uint64_t to = 3000000000ULL;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &to, NULL);
    rcvid_t rid = MsgReceivePulse(chid, &p, sizeof(p), NULL);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    if (rid == -1) {
        printf("[client] RESULT: no pulse within 3 s (errno=%d %s)\n", errno, strerror(errno));
        return 1;
    }
    printf("[client] RESULT: pulse code=%d value=0x%x after %.1f ms\n", p.code, (unsigned)p.value.sival_int, ms);
    close(fd);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc > 1 && strcmp(argv[1], "server") == 0) return run_server();
    if (argc > 1 && strcmp(argv[1], "client") == 0) return run_client();
    fprintf(stderr, "usage: %s server|client\n", argv[0]);
    return 2;
}
