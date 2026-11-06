#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

/* Include the actual parser and serializer to exercise static wire helpers. */
#include "message.c"

static time_t monotonic_sec = 1000;
static time_t realtime_sec = 1700000000;
static long realtime_nsec = 123456000;

int
__wrap_clock_gettime(clockid_t id, struct timespec *ts)
{
    assert(id == CLOCK_REALTIME || id == CLOCK_MONOTONIC);
    ts->tv_sec = id == CLOCK_REALTIME ? realtime_sec : monotonic_sec;
    ts->tv_nsec = id == CLOCK_REALTIME ? realtime_nsec : 123456000;
    return 0;
}

static unsigned int
sent_hello(struct interface *ifp)
{
    unsigned int stamp;
    ifp->buf.len = 0;
    ifp->buf.hello = -1;
    buffer_hello(&ifp->buf, ifp, 1, 100);
    assert(ifp->buf.len == 14);
    assert(fill_rtt_message(&ifp->buf, ifp) == 1);
    DO_NTOHL(stamp, ifp->buf.buf + 10);
    return stamp;
}

static void
ihu(struct interface *ifp, const unsigned char *peer, uint32_t sent,
    uint32_t received)
{
    unsigned char packet[22] = {42, 2, 0, 18, MESSAGE_IHU, 16,
                                AE_WILDCARD, 0, 1, 0, 0, 100,
                                SUBTLV_TIMESTAMP, 8};
    DO_HTONL(packet + 14, sent);
    DO_HTONL(packet + 18, received);
    parse_packet(peer, ifp, packet, sizeof(packet), peer);
}

static void
loss_tests(struct interface *ifp)
{
    struct neighbour n = {0};
    unsigned int old;
    n.ifp = ifp;
    n.hello.seqno = n.uhello.seqno = -1;
    ifp->cost = 1;
    ifp->rtt_decay = 16;

    /* Initial multicast Hello starts at 100% receive rate. */
    update_neighbour(&n, &n.hello, 0, 100, 100);
    assert(n.hello_receive_rate == 32768 && neighbour_rxcost(&n) == 1);

    /* Timer-detected missed Hello decays rate and adds independent penalty. */
    now.tv_sec += 2;
    update_neighbour(&n, &n.hello, 0, -1, 0);
    assert(n.hello_receive_rate == 30720);
    assert(neighbour_rxcost(&n) == 18);

    /* Unicast Hellos do not alter multicast loss EWMA. */
    old = n.hello_receive_rate;
    update_neighbour(&n, &n.uhello, 1, 11, 100);
    assert(n.hello_receive_rate == old);

    /* Sequence gaps within the 16-Hello window decay the EWMA. */
    now.tv_sec += 4;
    update_neighbour(&n, &n.hello, 0, 105, 100);
    assert(n.hello_receive_rate < old && neighbour_rxcost(&n) > 18);

    /* Neighbour reboot (backward jump) or expired reach window resets rate. */
    update_neighbour(&n, &n.hello, 0, 50, 100);
    assert(n.hello_receive_rate == 32768 && neighbour_rxcost(&n) == 1);
    update_neighbour(&n, &n.hello, 0, 200, 100);
    assert(n.hello_receive_rate == 32768 && neighbour_rxcost(&n) == 1);

    /* 16-bit seqno wraparound stays continuous. */
    n.hello.reach = 0;
    update_neighbour(&n, &n.hello, 0, 65535, 100);
    now.tv_sec++;
    update_neighbour(&n, &n.hello, 0, 0, 100);
    assert(n.hello_receive_rate == 32768);
}

int
main(void)
{
    unsigned char storage[1500] = {0};
    const unsigned char peer[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0,
                                    0, 0, 0, 0, 0, 0, 0, 2};
    struct interface ifp = {0};
    struct neighbour *n;
    unsigned int stamp, echoed;

    strcpy(ifp.name, "test0");
    ifp.flags = IF_UP | IF_LQ | IF_TIMESTAMPS;
    ifp.cost = 256;
    ifp.rtt_decay = 128;
    ifp.rtt_min = 10000;
    ifp.rtt_max = 110000;
    ifp.max_rtt_penalty = 1000;
    ifp.hello_interval = 1000;
    ifp.buf.buf = storage;
    ifp.buf.size = sizeof(storage);
    ifp.buf.hello = -1;

    gettime(&now);
    n = find_neighbour(peer, &ifp);
    assert(n);
    n->hello.reach = 0xffff;
    n->hello.time = now;
    n->hello_receive_rate = 32768;

    /* First OWD sample initializes rtt directly and computes directional cost. */
    stamp = sent_hello(&ifp);
    ihu(&ifp, peer, stamp, stamp + 60000);
    assert(n->rtt == 60000 && valid_rtt(n));
    assert(neighbour_cost(n) == 756);

    /* Subsequent sample is smoothed by rtt_decay (128/256 = 0.5). */
    ihu(&ifp, peer, stamp, stamp + 20000);
    assert(n->rtt == 40000);

    /* Out-of-window samples (< -10ms or >= 10s) are ignored; small negative skew clamps to 0. */
    ihu(&ifp, peer, stamp, stamp - 20000);
    assert(n->rtt == 40000);
    ihu(&ifp, peer, stamp, stamp + 10000000);
    assert(n->rtt == 40000);
    ifp.rtt_decay = 256;
    ihu(&ifp, peer, stamp, stamp - 5000);
    assert(n->rtt == 0);

    /* 32-bit microsecond timestamp wraparound across UINT32_MAX. */
    ihu(&ifp, peer, UINT32_MAX - 999, 1000);
    assert(n->rtt == 2000);

    /* Receiving a Hello records timestamps and echoes them once in IHU. */
    unsigned char hello[] = {42, 2, 0, 14, MESSAGE_HELLO, 12,
                             0, 0, 0, 1, 0, 100, SUBTLV_TIMESTAMP, 4,
                             0, 0, 0x27, 0x10};
    parse_packet(peer, &ifp, hello, sizeof(hello), peer);
    assert(n->hello_send_us == 10000 && n->hello_rtt_receive_us == walltime_us());

    ifp.buf.len = 0;
    ifp.buf.hello = -1;
    send_ihu(n, &ifp);
    assert(ifp.buf.len == 26 && storage[16] == SUBTLV_TIMESTAMP && storage[17] == 8);
    DO_NTOHL(echoed, storage + 18);
    assert(echoed == 10000);
    DO_NTOHL(echoed, storage + 22);
    assert(echoed == n->hello_rtt_receive_us);

    /* A second IHU before a new Hello does not repeat the consumed timestamp. */
    ifp.buf.len = 0;
    send_ihu(n, &ifp);
    assert(ifp.buf.len == 16);

    loss_tests(&ifp);

    free(n->buf.buf);
    free(n);
    neighs = NULL;
    puts("PASS: OWD metrics, timestamp echo and loss EWMA");
    return 0;
}
