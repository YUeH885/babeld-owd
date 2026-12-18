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

static int kroute_calls = 0;
static int kroute_last_op = -1;
static unsigned int kroute_last_metric = 0;
static unsigned int kroute_last_newmetric = 0;

int
__wrap_kernel_route(int operation, int table,
                    const unsigned char *dest, unsigned short plen,
                    const unsigned char *src, unsigned short src_plen,
                    const unsigned char *pref_src,
                    const unsigned char *gate, int ifindex, unsigned int metric,
                    const unsigned char *newgate, int newifindex,
                    unsigned int newmetric, int newtable)
{
    (void)table; (void)dest; (void)plen;
    (void)src; (void)src_plen; (void)pref_src; (void)gate;
    (void)ifindex; (void)newgate; (void)newifindex;
    (void)newtable;
    kroute_calls++;
    kroute_last_op = operation;
    kroute_last_metric = metric;
    kroute_last_newmetric = newmetric;
    return 1;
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
    unsigned int old1, old2, peak_penalty = 0;
    int i;
    const unsigned int decays[] = {1, 4, 8};

    n.ifp = ifp;
    n.hello.seqno = n.uhello.seqno = -1;
    ifp->cost = 1;
    ifp->rtt_decay = 16;
    ifp->loss_decay = DEFAULT_LOSS_DECAY;
    ifp->loss_penalty = DEFAULT_LOSS_PENALTY;

    /* Unicast-only Hello without multicast reachability must remain INFINITY. */
    update_neighbour(&n, &n.uhello, 1, 1, 400);
    assert(n.hello.reach == 0 && n.uhello.reach == 0x8000);
    assert(neighbour_rxcost(&n) == INFINITY);

    /* Initial multicast Hello starts at 0% loss. */
    update_neighbour(&n, &n.hello, 0, 100, 400);
    assert(n.hello_loss1 == 0 && n.hello_loss2 == 0 && neighbour_rxcost(&n) == 1);

    /* Nonlinear penalty curve: quadratic below 5%, continuous at 5%, p/(1-p) above. */
    n.hello_loss2 = (LOSS_EWMA_ONE + 100) / 200; /* 0.5% */
    assert(neighbour_rxcost(&n) == 2);
    n.hello_loss2 = (LOSS_EWMA_ONE + 50) / 100;  /* 1.0% */
    assert(neighbour_rxcost(&n) == 5);
    n.hello_loss2 = (LOSS_EWMA_ONE * 2 + 50) / 100; /* 2.0% */
    assert(neighbour_rxcost(&n) == 17);
    n.hello_loss2 = 838860; /* Just below 5% knee */
    assert(neighbour_rxcost(&n) == 108);
    n.hello_loss2 = 838861; /* At 5% knee */
    assert(neighbour_rxcost(&n) == 108);
    n.hello_loss2 = (LOSS_EWMA_ONE + 5) / 10; /* 10.0% */
    assert(neighbour_rxcost(&n) == 228);
    n.hello_loss2 = LOSS_EWMA_ONE / 5; /* 20.0% */
    assert(neighbour_rxcost(&n) == 512);
    n.hello_loss2 = LOSS_EWMA_ONE / 2; /* 50.0% */
    assert(neighbour_rxcost(&n) == 2049);

    /* Changing loss_penalty scales penalty without altering base cost. */
    ifp->loss_penalty = 4096;
    assert(neighbour_rxcost(&n) == 4097);
    ifp->loss_penalty = DEFAULT_LOSS_PENALTY;

    /* Single isolated missed Hello stays below default route hysteresis (peak <= 5),
       and stops reporting changes once integer cost returns to base cost. */
    n.hello_loss1 = n.hello_loss2 = 0;
    now.tv_sec += 8;
    update_neighbour(&n, &n.hello, 0, 102, 400); /* 1 missed Hello (seqno 101) */
    for(i = 0; i < 200; i++) {
        unsigned int pen = neighbour_rxcost(&n) - ifp->cost;
        int changed;
        if(pen > peak_penalty)
            peak_penalty = pen;
        now.tv_sec += 4;
        changed = update_neighbour(&n, &n.hello, 0, (103 + i) & 0xFFFF, 400);
        if(i >= 150) {
            assert(n.hello_loss2 > 0 && neighbour_rxcost(&n) == ifp->cost);
            assert(changed == 0);
        }
    }
    assert(peak_penalty == 5);

    /* Q24 precision: 0.5% periodic loss converges accurately across decay values. */
    for(i = 0; i < 3; i++) {
        uint64_t sum = 0;
        int step;
        unsigned int seq = 0;
        ifp->loss_decay = decays[i];
        n.hello.reach = 0;
        n.hello.seqno = -1;
        n.hello_loss1 = n.hello_loss2 = 0;
        update_neighbour(&n, &n.hello, 0, seq, 400);
        for(step = 1; step <= 20000; step++) {
            now.tv_sec += 4;
            seq = (seq + 1) & 0xFFFF;
            if(step % 200 == 0) {
                /* Skip this seqno; next Hello will report missed_hellos = 1. */
                continue;
            }
            update_neighbour(&n, &n.hello, 0, seq, 400);
            if(step > 10000)
                sum += n.hello_loss2;
        }
        /* Average over 10000 steps (9950 received Hellos): within 0.495%..0.505%. */
        {
            uint64_t avg = sum / 9950;
            uint64_t lo = (uint64_t)LOSS_EWMA_ONE * 495 / 100000;
            uint64_t hi = (uint64_t)LOSS_EWMA_ONE * 505 / 100000;
            assert(avg >= lo && avg <= hi);
        }
    }
    ifp->loss_decay = DEFAULT_LOSS_DECAY;

    /* Unicast Hellos do not alter multicast loss EWMA. */
    old1 = n.hello_loss1;
    old2 = n.hello_loss2;
    update_neighbour(&n, &n.uhello, 1, 11, 400);
    assert(n.hello_loss1 == old1 && n.hello_loss2 == old2);

    /* Full decay saturates to INFINITY without overflow and recovers on next Hello. */
    ifp->loss_decay = 256;
    ifp->loss_penalty = 0xFFFF;
    now.tv_sec += 8;
    update_neighbour(&n, &n.hello, 0, -1, 0);
    assert(n.hello_loss2 == LOSS_EWMA_ONE && neighbour_rxcost(&n) == INFINITY);
    now.tv_sec += 4;
    update_neighbour(&n, &n.hello, 0, (n.hello.seqno + 1) & 0xFFFF, 400);
    assert(n.hello_loss1 == 0 && n.hello_loss2 == 0 && neighbour_rxcost(&n) == 1);
    ifp->loss_decay = DEFAULT_LOSS_DECAY;
    ifp->loss_penalty = DEFAULT_LOSS_PENALTY;

    /* Neighbour reboot (backward jump) or expired reach window resets loss EWMA. */
    n.hello_loss1 = n.hello_loss2 = LOSS_EWMA_ONE / 10;
    update_neighbour(&n, &n.hello, 0, (n.hello.seqno - 50) & 0xFFFF, 400);
    assert(n.hello_loss1 == 0 && n.hello_loss2 == 0 && neighbour_rxcost(&n) == 1);

    /* 16-bit seqno wraparound stays continuous. */
    n.hello.reach = 0;
    update_neighbour(&n, &n.hello, 0, 65535, 400);
    now.tv_sec += 4;
    update_neighbour(&n, &n.hello, 0, 0, 400);
    assert(n.hello_loss1 == 0 && n.hello_loss2 == 0);
}

static void
hysteresis_tests(void)
{
    struct interface if1 = {0}, if2 = {0};
    struct neighbour n1 = {0}, n2 = {0}, peer_view = {0};
    const unsigned char id[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    const unsigned char prefix[16] = {0xfd, 0x6a, 0, 0, 0, 0, 0, 0,
                                      0, 0, 0, 0, 0, 0, 0, 1};
    const unsigned char zero[16] = {0};
    const unsigned char nh1[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0,
                                   0, 0, 0, 0, 0, 0, 0, 1};
    const unsigned char nh2[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0,
                                   0, 0, 0, 0, 0, 0, 0, 2};
    struct babel_route *r1, *r2;
    int i;

    change_smoothing_half_life(4);
    route_hysteresis = DEFAULT_ROUTE_HYSTERESIS;

    strcpy(if1.name, "sim1");
    strcpy(if2.name, "sim2");
    if1.ifindex = 101;
    if2.ifindex = 102;
    if1.flags = if2.flags = IF_UP | IF_LQ | IF_TIMESTAMPS;
    if1.cost = if2.cost = 1;
    if1.rtt_min = if2.rtt_min = 1000;
    if1.rtt_max = if2.rtt_max = 301000;
    if1.max_rtt_penalty = if2.max_rtt_penalty = 300;
    if1.loss_decay = if2.loss_decay = DEFAULT_LOSS_DECAY;
    if1.loss_penalty = if2.loss_penalty = DEFAULT_LOSS_PENALTY;

    n1.ifp = &if1;
    n2.ifp = &if2;
    memcpy(n1.address, nh1, 16);
    memcpy(n2.address, nh2, 16);
    n1.hello.reach = n2.hello.reach = 0xFFFF;
    n1.hello.time = n2.hello.time = now;
    n1.txcost = n2.txcost = 1;
    n1.rtt = n2.rtt = 21000; /* rttcost = 20, total cost = 21 */
    n1.rtt_time = n2.rtt_time = now;

    /* Peer-side Hello loss tracker for n1's forward path. */
    peer_view.ifp = &if1;
    peer_view.hello.seqno = peer_view.uhello.seqno = -1;
    update_neighbour(&peer_view, &peer_view.hello, 0, 100, 400);

    r1 = update_route(id, prefix, 128, zero, 0, 1, 0, 600, &n1, nh1);
    r2 = update_route(id, prefix, 128, zero, 0, 1, 0, 600, &n2, nh2);
    assert(r1 && r2 && r1->installed && !r2->installed);

    /* Converge initial smoothed metrics. */
    now.tv_sec += 120;
    n1.hello.time = n2.hello.time = n1.rtt_time = n2.rtt_time = now;
    peer_view.hello.time = now;
    r1->time = r2->time = now.tv_sec;
    assert(route_smoothed_metric(r1) == 21 && route_smoothed_metric(r2) == 21);

    /* Isolated single missed Hello on equal-cost primary must not cause a flap. */
    now.tv_sec += 8;
    n1.hello.time = n2.hello.time = n1.rtt_time = n2.rtt_time = now;
    r1->time = r2->time = now.tv_sec;
    update_neighbour(&peer_view, &peer_view.hello, 0, 102, 400);
    n1.txcost = neighbour_rxcost(&peer_view);
    update_route_metric(r1);
    for(i = 0; i < 150; i++) {
        assert(r1->installed && !r2->installed);
        now.tv_sec += 4;
        n1.hello.time = n2.hello.time = n1.rtt_time = n2.rtt_time = now;
        r1->time = r2->time = now.tv_sec;
        update_neighbour(&peer_view, &peer_view.hello, 0, (103 + i) & 0xFFFF, 400);
        n1.txcost = neighbour_rxcost(&peer_view);
        update_route_metric(r1);
        consider_route(r2);
    }

    /* Candidate better by exactly route_hysteresis (8) does not switch. */
    n1.txcost = 1;
    n1.rtt = 21000; /* cost 21 */
    n2.rtt = 13000; /* cost 13 (diff = 8) */
    update_route_metric(r1);
    update_route_metric(r2);
    now.tv_sec += 120;
    n1.hello.time = n2.hello.time = n1.rtt_time = n2.rtt_time = now;
    r1->time = r2->time = now.tv_sec;
    consider_route(r2);
    assert(r1->installed && !r2->installed);

    /* Candidate better by route_hysteresis + 1 (9) switches. */
    n2.rtt = 12000; /* cost 12 (diff = 9) */
    update_route_metric(r2);
    now.tv_sec += 120;
    n1.hello.time = n2.hello.time = n1.rtt_time = n2.rtt_time = now;
    r1->time = r2->time = now.tv_sec;
    consider_route(r2);
    assert(r2->installed && !r1->installed);

    /* Unreachable installed route fails over immediately regardless of hysteresis. */
    route_hysteresis = 1000;
    n2.txcost = INFINITY;
    update_route_metric(r2);
    assert(r1->installed && !r2->installed);

    route_hysteresis = DEFAULT_ROUTE_HYSTERESIS;
    flush_all_routes();
}

static void
kernel_metric_hysteresis_tests(void)
{
    struct interface if1 = {0}, if2 = {0};
    struct neighbour n1 = {0}, n2 = {0};
    const unsigned char id[8] = {9, 8, 7, 6, 5, 4, 3, 2};
    const unsigned char prefix[16] = {0xfd, 0x6a, 0, 0, 0, 0, 0, 0,
                                      0, 0, 0, 0, 0, 0, 0, 9};
    const unsigned char zero[16] = {0};
    const unsigned char nh1[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0,
                                   0, 0, 0, 0, 0, 0, 0, 11};
    const unsigned char nh2[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0,
                                   0, 0, 0, 0, 0, 0, 0, 12};
    struct babel_route *r1, *r2;
    int saved_reflect = reflect_kernel_metric;
    int saved_kmetric = kernel_metric;
    int calls;

    change_smoothing_half_life(0);
    reflect_kernel_metric = 1;
    kernel_metric = 0;
    route_hysteresis = 0;
    kernel_metric_hysteresis = DEFAULT_KERNEL_METRIC_HYSTERESIS;

    strcpy(if1.name, "km1");
    strcpy(if2.name, "km2");
    if1.ifindex = 201;
    if2.ifindex = 202;
    if1.flags = if2.flags = IF_UP | IF_LQ | IF_TIMESTAMPS;
    if1.cost = if2.cost = 1;
    if1.rtt_min = if2.rtt_min = 1000;
    if1.rtt_max = if2.rtt_max = 301000;
    if1.max_rtt_penalty = if2.max_rtt_penalty = 300;
    if1.loss_decay = if2.loss_decay = DEFAULT_LOSS_DECAY;
    if1.loss_penalty = if2.loss_penalty = DEFAULT_LOSS_PENALTY;

    n1.ifp = &if1;
    n2.ifp = &if2;
    memcpy(n1.address, nh1, 16);
    memcpy(n2.address, nh2, 16);
    n1.hello.reach = n2.hello.reach = 0xFFFF;
    n1.hello.time = n2.hello.time = now;
    n1.txcost = n2.txcost = 1;
    n1.rtt = 21000; /* cost 21 */
    n2.rtt = 101000; /* cost 101 */
    n1.rtt_time = n2.rtt_time = now;

    kroute_calls = 0;
    r1 = update_route(id, prefix, 128, zero, 0, 1, 0, 600, &n1, nh1);
    assert(r1 && r1->installed && r1->installed_metric == 21);
    assert(kroute_calls == 1 && kroute_last_op == ROUTE_ADD &&
           kroute_last_metric == 21);

    /* Drift within +/- kernel_metric_hysteresis (8) does not touch the kernel. */
    n1.rtt = 29000; /* cost 29 (diff = +8) */
    update_route_metric(r1);
    assert(route_metric(r1) == 29 && r1->installed_metric == 21);
    assert(kroute_calls == 1);

    n1.rtt = 13000; /* cost 13 (diff = -8) */
    update_route_metric(r1);
    assert(route_metric(r1) == 13 && r1->installed_metric == 21);
    assert(kroute_calls == 1);

    /* Drift by kernel_metric_hysteresis + 1 (9) updates kernel and re-centers. */
    n1.rtt = 30000; /* cost 30 (diff = +9) */
    update_route_metric(r1);
    assert(route_metric(r1) == 30 && r1->installed_metric == 30);
    assert(kroute_calls == 2 && kroute_last_op == ROUTE_MODIFY &&
           kroute_last_metric == 21 && kroute_last_newmetric == 30);

    /* Small reverse jitter after re-centering does not oscillate. */
    n1.rtt = 29000; /* cost 29 (diff = -1 from 30) */
    update_route_metric(r1);
    assert(route_metric(r1) == 29 && r1->installed_metric == 30);
    assert(kroute_calls == 2);

    /* Switching routes flushes the installed kernel priority (30), not 29. */
    n2.rtt = 12000; /* cost 12 */
    r2 = update_route(id, prefix, 128, zero, 0, 1, 0, 600, &n2, nh2);
    assert(r2 && r2->installed && !r1->installed && r2->installed_metric == 12);
    assert(kroute_calls == 3 && kroute_last_op == ROUTE_MODIFY &&
           kroute_last_metric == 30 && kroute_last_newmetric == 12);

    /* Uninstalling flushes the installed kernel priority (12), not drifted 20. */
    n2.rtt = 20000; /* cost 20 (diff = +8 <= 8) */
    update_route_metric(r2);
    assert(route_metric(r2) == 20 && r2->installed_metric == 12);
    assert(kroute_calls == 3);

    calls = kroute_calls;
    uninstall_route(r2);
    assert(!r2->installed);
    assert(kroute_calls == calls + 1 && kroute_last_op == ROUTE_FLUSH &&
           kroute_last_metric == 12);

    /* Retraction and recovery bypass kernel_metric_hysteresis immediately. */
    flush_all_routes();
    kernel_metric_hysteresis = 1000;

    n1.txcost = 1;
    n1.rtt = 20000; /* cost 20 */
    r1 = update_route(id, prefix, 128, zero, 0, 2, 0, 600, &n1, nh1);
    assert(r1 && r1->installed && r1->installed_metric == 20);
    calls = kroute_calls;
    n1.txcost = INFINITY;
    update_route_metric(r1);
    assert(r1->installed && r1->installed_metric == KERNEL_INFINITY);
    assert(kroute_calls == calls + 1 && kroute_last_op == ROUTE_MODIFY &&
           kroute_last_metric == 20 && kroute_last_newmetric == KERNEL_INFINITY);

    calls = kroute_calls;
    n1.txcost = 1;
    update_route_metric(r1);
    assert(r1->installed && r1->installed_metric == 20);
    assert(kroute_calls == calls + 1 && kroute_last_op == ROUTE_MODIFY &&
           kroute_last_metric == KERNEL_INFINITY && kroute_last_newmetric == 20);

    /* Setting kernel_metric_hysteresis = 0 restores 1-unit updates. */
    kernel_metric_hysteresis = 0;
    calls = kroute_calls;
    n1.rtt = 21000; /* cost 21 (diff = +1) */
    update_route_metric(r1);
    assert(r1->installed_metric == 21);
    assert(kroute_calls == calls + 1 && kroute_last_op == ROUTE_MODIFY &&
           kroute_last_metric == 20 && kroute_last_newmetric == 21);

    flush_all_routes();
    reflect_kernel_metric = saved_reflect;
    kernel_metric = saved_kmetric;
    route_hysteresis = DEFAULT_ROUTE_HYSTERESIS;
    kernel_metric_hysteresis = DEFAULT_KERNEL_METRIC_HYSTERESIS;
}

static void
config_tests(void)
{
    char valid_default[] = "default loss-decay 6 loss-penalty 4096\n";
    char valid_if0[] = "interface tun0 loss-decay 4\n";
    char valid_if1[] = "interface tun1 loss-penalty 1024\n";
    char valid_hyst[] = "route-hysteresis 12\n";
    char valid_hyst_runtime[] = "route-hysteresis 0\n";
    char bad_decay_low[] = "default loss-decay 0\n";
    char bad_decay_high[] = "default loss-decay 257\n";
    char bad_decay_trunc[] = "default loss-decay 4294967297\n";
    char bad_penalty_low[] = "default loss-penalty 0\n";
    char bad_penalty_high[] = "default loss-penalty 65536\n";
    char bad_penalty_trunc[] = "default loss-penalty 4294967298\n";
    char bad_hyst_low[] = "route-hysteresis -1\n";
    char bad_hyst_high[] = "route-hysteresis 65536\n";
    char bad_hyst_extra[] = "route-hysteresis 0 extra\n";
    char valid_km_hyst[] = "kernel-metric-hysteresis 24\n";
    char valid_km_hyst_runtime[] = "kernel-metric-hysteresis 0\n";
    char bad_km_hyst_low[] = "kernel-metric-hysteresis -1\n";
    char bad_km_hyst_high[] = "kernel-metric-hysteresis 65536\n";
    char bad_km_hyst_extra[] = "kernel-metric-hysteresis 0 extra\n";
    struct interface *ifp;
    int seen_tun0 = 0, seen_tun1 = 0;

    assert(parse_config_from_string(bad_decay_low,
                                    sizeof(bad_decay_low) - 1, NULL) < 0);
    assert(parse_config_from_string(bad_decay_high,
                                    sizeof(bad_decay_high) - 1, NULL) < 0);
    assert(parse_config_from_string(bad_decay_trunc,
                                    sizeof(bad_decay_trunc) - 1, NULL) < 0);
    assert(parse_config_from_string(bad_penalty_low,
                                    sizeof(bad_penalty_low) - 1, NULL) < 0);
    assert(parse_config_from_string(bad_penalty_high,
                                    sizeof(bad_penalty_high) - 1, NULL) < 0);
    assert(parse_config_from_string(bad_penalty_trunc,
                                    sizeof(bad_penalty_trunc) - 1, NULL) < 0);
    assert(parse_config_from_string(bad_hyst_low,
                                    sizeof(bad_hyst_low) - 1, NULL) < 0);
    assert(parse_config_from_string(bad_hyst_high,
                                    sizeof(bad_hyst_high) - 1, NULL) < 0);

    assert(parse_config_from_string(valid_hyst,
                                    sizeof(valid_hyst) - 1, NULL) ==
           CONFIG_ACTION_DONE);
    assert(route_hysteresis == 12);

    /* Malformed trailing tokens must fail without mutating route_hysteresis. */
    assert(parse_config_from_string(bad_hyst_extra,
                                    sizeof(bad_hyst_extra) - 1, NULL) < 0);
    assert(route_hysteresis == 12);

    assert(parse_config_from_string(bad_km_hyst_low,
                                    sizeof(bad_km_hyst_low) - 1, NULL) < 0);
    assert(parse_config_from_string(bad_km_hyst_high,
                                    sizeof(bad_km_hyst_high) - 1, NULL) < 0);
    assert(parse_config_from_string(valid_km_hyst,
                                    sizeof(valid_km_hyst) - 1, NULL) ==
           CONFIG_ACTION_DONE);
    assert(kernel_metric_hysteresis == 24);
    assert(parse_config_from_string(bad_km_hyst_extra,
                                    sizeof(bad_km_hyst_extra) - 1, NULL) < 0);
    assert(kernel_metric_hysteresis == 24);

    assert(parse_config_from_string(valid_default,
                                    sizeof(valid_default) - 1, NULL) ==
           CONFIG_ACTION_DONE);
    assert(default_interface_conf != NULL);
    assert(default_interface_conf->loss_decay == 6);
    assert(default_interface_conf->loss_penalty == 4096);

    assert(parse_config_from_string(valid_if0,
                                    sizeof(valid_if0) - 1, NULL) ==
           CONFIG_ACTION_DONE);
    assert(parse_config_from_string(valid_if1,
                                    sizeof(valid_if1) - 1, NULL) ==
           CONFIG_ACTION_DONE);
    assert(finalise_config() == 1);

    /* route-hysteresis remains tunable at runtime when local_server_write is enabled,
       and trailing garbage still fails atomically. */
    local_server_write = 1;
    assert(parse_config_from_string(bad_hyst_extra,
                                    sizeof(bad_hyst_extra) - 1, NULL) < 0);
    assert(route_hysteresis == 12);
    assert(parse_config_from_string(valid_hyst_runtime,
                                    sizeof(valid_hyst_runtime) - 1, NULL) ==
           CONFIG_ACTION_DONE);
    assert(route_hysteresis == 0);
    assert(parse_config_from_string(bad_km_hyst_extra,
                                    sizeof(bad_km_hyst_extra) - 1, NULL) < 0);
    assert(kernel_metric_hysteresis == 24);
    assert(parse_config_from_string(valid_km_hyst_runtime,
                                    sizeof(valid_km_hyst_runtime) - 1, NULL) ==
           CONFIG_ACTION_DONE);
    assert(kernel_metric_hysteresis == 0);
    kernel_metric_hysteresis = DEFAULT_KERNEL_METRIC_HYSTERESIS;
    local_server_write = 0;

    FOR_ALL_INTERFACES(ifp) {
        if(strcmp(ifp->name, "tun0") == 0) {
            assert(IF_CONF(ifp, loss_decay) == 4);
            assert(IF_CONF(ifp, loss_penalty) == 4096);
            seen_tun0 = 1;
        } else if(strcmp(ifp->name, "tun1") == 0) {
            assert(IF_CONF(ifp, loss_decay) == 6);
            assert(IF_CONF(ifp, loss_penalty) == 1024);
            seen_tun1 = 1;
        }
    }
    assert(seen_tun0 && seen_tun1);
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
    n->hello_loss1 = 0;
    n->hello_loss2 = 0;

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
    config_tests();
    hysteresis_tests();
    kernel_metric_hysteresis_tests();

    free(n->buf.buf);
    free(n);
    neighs = NULL;
    puts("PASS: OWD metrics, timestamp echo and loss EWMA");
    return 0;
}
