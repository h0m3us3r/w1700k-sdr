// SPDX-License-Identifier: MIT
// w1700k-stream: receives the W1700K's UDP export and serves it to every consumer on this host
// through shared memory (include/w1700k_stream.h): in order, unpacked to complex int16, with the
// receiver's DC offset and I/Q imbalance taken out (iqfix.h; --iq-correct off: as the radio gave
// them), and on request corrected for the radio's decimation roll-off (flatten.h).
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <sys/resource.h>

#include "ingest.h"
#include "awake.h"
#include "flatten.h"
#include "placement.h"
#include "publish.h"

namespace {

// The reorder ring's default: 1 GiB, 0.84 s at 320 Msps. The publisher waits 250 ms for a late
// slice (publish.cpp), and never while more than half the ring is newer; at 320 Msps a quarter of
// a second is 39,000 slices, more than the 256 MiB this ring used to be could hold in wait.
constexpr unsigned kReceiveMib = 1024;
constexpr int kNice = -10;

std::atomic<bool> stop_requested{false};
void on_signal(int) { stop_requested = true; }

// This process's soft limit on how far it may raise its priority, taken up to its hard limit.
// `init/host/link keep` gives the user the hard limit alone: the kernel judges a nice level by
// the soft one, so the user's other programs stay where they are, and this one asks.
void take_nice_limit()
{
    rlimit limit{};
    if (getrlimit(RLIMIT_NICE, &limit) || limit.rlim_cur >= limit.rlim_max) return;
    limit.rlim_cur = limit.rlim_max;
    setrlimit(RLIMIT_NICE, &limit);
}

void usage()
{
    std::fprintf(stderr,
                 "usage: w1700k-stream [options]\n"
                 "  --bind IP         the stream's destination address on this host (default 10.77.0.10;\n"
                 "                    0.0.0.0 for a stream by two of the unit's ports to two adapters)\n"
                 "  --port N          its UDP port (default 7700)\n"
                 "  --unit IP         take the stream from this sender alone (default: from any; the stream's\n"
                 "                    link is meant to hold the unit and this host and nothing else); twice\n"
                 "                    for a unit that sends by two ports, from two addresses\n"
                 "  --rx-threads N    UDP sockets and receive threads (default 8)\n"
                 "  --workers N       unpacking and correction threads (default 6)\n"
                 "  --ring-mib N      the shared sample ring, a power of two (default 512: 0.42 s at 320 Msps)\n"
                 "  --receive-mib N   the reorder ring, a power of two (default 1024: a late slice is waited\n"
                 "                    for 250 ms, never past half of the ring)\n"
                 "  --name NAME       the shared-memory object (default /w1700k-stream)\n"
                 "  --report S        a JSON status line every S seconds (default 0: none)\n"
                 "  --share-irq-cpu   run also on the CPU that takes the interface's packets (default: where\n"
                 "                    one CPU takes them all, as with a USB adapter, stay off it)\n"
                 "  --deep-idle       let the host idle as deeply as it likes while a stream arrives (default:\n"
                 "                    ask the kernel to keep the CPUs out of deep idle for as long as one does)\n"
                 "  --own-priority    run at the priority it was started with (default: nice -10, where the\n"
                 "                    user may, so that a busy host does not starve the receive threads)\n"
                 "  --iq-correct on|off  take the receiver's DC offset and I/Q imbalance out of the samples, each\n"
                 "                    channel by its own estimate from the stream (default on; consumers may\n"
                 "                    change it, the header's iq_correct)\n"
                 "  --measure-plans   serve nothing: find FFTW's measured plans of the correction's transforms\n"
                 "                    and keep them for later runs, as a service that lacks them has done in\n"
                 "                    the background by itself\n");
}

unsigned positive(const std::string &option, const std::string &text, unsigned long max)
{
    size_t used = 0;
    unsigned long v = 0;
    try {
        v = std::stoul(text, &used);
    } catch (const std::logic_error &) {
        used = 0;
    }
    if (!used || used != text.size() || v == 0 || v > max)
        throw std::runtime_error(option + " needs an integer 1.." + std::to_string(max) + ", not \"" + text + "\"");
    return unsigned(v);
}

}  // namespace

int main(int argc, char **argv)
{
    std::string bind = "10.77.0.10", name = W1700K_STREAM_NAME;
    std::vector<std::string> units;
    unsigned port = 7700, rx_threads = 8, workers = 6, ring_mib = 512, receive_mib = kReceiveMib, report = 0;
    bool share_irq_cpu = false, deep_idle = false, own_priority = false, measure_plans = false, iq_correct = true;
    try {
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            auto value = [&]() -> std::string {
                if (i + 1 >= argc) throw std::runtime_error(arg + " needs a value");
                return argv[++i];
            };
            if (arg == "--bind") bind = value();
            else if (arg == "--port") port = positive(arg, value(), 65535);
            else if (arg == "--unit") {
                units.push_back(value());
                if (units.size() > Ingest::kUnits)
                    throw std::runtime_error("--unit at most " + std::to_string(Ingest::kUnits) + " times");
            }
            else if (arg == "--rx-threads") rx_threads = positive(arg, value(), 64);
            else if (arg == "--workers") workers = positive(arg, value(), 64);
            else if (arg == "--ring-mib") ring_mib = positive(arg, value(), 1u << 16);
            else if (arg == "--receive-mib") receive_mib = positive(arg, value(), 1u << 14);
            else if (arg == "--name") name = value();
            else if (arg == "--report") report = positive(arg, value(), 3600);
            else if (arg == "--share-irq-cpu") share_irq_cpu = true;
            else if (arg == "--deep-idle") deep_idle = true;
            else if (arg == "--own-priority") own_priority = true;
            else if (arg == "--measure-plans") measure_plans = true;
            else if (arg == "--iq-correct") {
                const std::string v = value();
                if (v != "on" && v != "off") throw std::runtime_error("--iq-correct needs on or off, not \"" + v + "\"");
                iq_correct = v == "on";
            }
            else if (arg == "-h" || arg == "--help") {
                usage();
                return 0;
            } else {
                throw std::runtime_error("unknown option " + arg);
            }
        }
        if (ring_mib & (ring_mib - 1)) throw std::runtime_error("--ring-mib must be a power of two");
        if (receive_mib & (receive_mib - 1) || receive_mib < 64)
            throw std::runtime_error("--receive-mib must be a power of two, at least 64");
    } catch (const std::exception &e) {
        std::fprintf(stderr, "w1700k-stream: %s\n", e.what());
        usage();
        return 2;
    }

    if (measure_plans) {
        try {
            return flatten_plans::measure();
        } catch (const std::exception &e) {
            std::fprintf(stderr, "w1700k-stream: %s\n", e.what());
            return 1;
        }
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    // Before any thread is started: each inherits it. On a host with every CPU busy the receive
    // threads at the ordinary priority were starved (2.1 % of a 320 Msps stream lost, 61,000
    // datagrams dropped at the sockets in a minute); at -10, 0.008 to 0.08 % (README.md).
    // Lowering nice is root's unless the user's limit allows it, which `init/host/link keep` sets:
    // the hard limit alone, so that no other program of the user is let to raise itself by it
    // (a soft limit that allowed -10 let a Chromium desktop application run at -8, and all it
    // started with it). The service takes its soft limit up to the hard one, then the priority.
    if (!own_priority) take_nice_limit();
    if (!own_priority && getpriority(PRIO_PROCESS, 0) > kNice && setpriority(PRIO_PROCESS, 0, kNice))
        std::fprintf(stderr,
                     "w1700k-stream: running at the ordinary priority (nice %d: %s); a busy host may starve it "
                     "(sudo init/host/link keep ..., then log in again)\n",
                     kNice, std::strerror(errno));
    try {
        // Before a socket is opened or a thread started. The service does not wait for the plans:
        // where FFTW measures by the clock (arm64 as distributions build it) they take most of a
        // minute, and until this was so the service took that long to start.
        bool plans_measured = flatten_plans::measured();
        if (!plans_measured) {
            const std::string kept = flatten_plans::path();
            if (kept.empty())
                std::fprintf(stderr,
                             "w1700k-stream: the correction's transforms run on FFTW's estimated plans: with neither "
                             "XDG_CACHE_HOME nor HOME there is nowhere to keep its measured ones\n");
            else if (flatten_plans::measure_in_background())
                std::fprintf(stderr,
                             "w1700k-stream: the correction's transforms run on FFTW's estimated plans for now; its "
                             "measured ones are being found in the background (a moment on most hosts, a minute "
                             "on some) and kept in %s\n",
                             kept.c_str());
            else
                std::fprintf(stderr,
                             "w1700k-stream: the correction's transforms run on FFTW's estimated plans: the "
                             "process that measures them could not be started (%s --measure-plans does it)\n",
                             argv[0]);
        }
        SharedRing shared(name, ring_mib * 128);
        __atomic_store_n(&shared.header()->iq_correct, uint64_t(iq_correct), __ATOMIC_RELEASE);  // before any consumer
        SampleRing received(receive_mib * 128);
        Ingest ingest(received, bind, port, rx_threads, units);
        Publisher publisher(received, ingest, shared.header(), workers);
        if (deep_idle) awake::state.store(awake::kRefused, std::memory_order_relaxed);  // as if it could not ask
        publisher.start();
        ingest.start();
        shared.ready();
        std::fprintf(stderr, "w1700k-stream: serving %s:%u as %s (%u MiB)\n", bind.c_str(), port, name.c_str(), ring_mib);
        auto last = std::chrono::steady_clock::now();
        // Looked at again every two seconds: the interface may appear, or its interrupt be
        // moved, after this service started.
        std::vector<int> avoided;
        unsigned tick = 0, plans_tick = 0;
        // The receive threads ask for the host to be kept awake when datagrams arrive; two
        // seconds without any, and it may sleep as it likes again.
        uint64_t arrived = 0;
        unsigned quiet = 0;
        while (!stop_requested) {
            const uint64_t datagrams = ingest.stats().datagrams;
            quiet = datagrams == arrived ? quiet + 1 : 0;
            arrived = datagrams;
            if (quiet == 20 && !deep_idle && awake::state.load(std::memory_order_relaxed) != awake::kIdle)
                awake::release();
            if (!share_irq_cpu && tick++ % 20 == 0) {
                // The interfaces the stream arrives by: the one that holds the address served, or,
                // serving every address, those whose networks hold the units' addresses (--unit).
                // Served on every address with no unit named, there is none to go by.
                std::vector<std::string> interfaces;
                if (bind != "0.0.0.0") {
                    interfaces.push_back(placement::interface_of(bind));
                } else {
                    for (const std::string &unit : units) {
                        const std::string interface = placement::interface_toward(unit);
                        if (!interface.empty() && std::find(interfaces.begin(), interfaces.end(), interface) == interfaces.end())
                            interfaces.push_back(interface);
                    }
                }
                std::vector<int> cpus;
                std::string names;
                for (const std::string &interface : interfaces) {
                    const int cpu = placement::receive_cpu(interface);
                    if (cpu < 0) continue;
                    if (std::find(cpus.begin(), cpus.end(), cpu) == cpus.end()) cpus.push_back(cpu);
                    names += (names.empty() ? "" : ", ") + interface + " (CPU " + std::to_string(cpu) + ")";
                }
                std::sort(cpus.begin(), cpus.end());
                if (cpus != avoided) {
                    placement::keep_off(cpus);
                    if (!cpus.empty())
                        std::fprintf(stderr, "w1700k-stream: staying off the CPU that takes every packet of %s\n",
                                     names.c_str());
                    else
                        std::fprintf(stderr, "w1700k-stream: on every CPU again\n");
                    avoided = cpus;
                    __atomic_store_n(&shared.header()->receive_cpu, uint64_t(cpus.empty() ? 0 : cpus.front() + 1),
                                     __ATOMIC_RELEASE);
                }
            }
            if (!plans_measured && ++plans_tick % 5 == 0 && flatten_plans::refresh()) {
                plans_measured = true;
                std::fprintf(stderr, "w1700k-stream: the correction's transforms now run on FFTW's measured plans\n");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (!report || std::chrono::steady_clock::now() - last < std::chrono::seconds(report)) continue;
            last = std::chrono::steady_clock::now();
            const w1700k_stream_header *h = shared.header();
            uint64_t run, newest;
            w1700k_stream_position(h, &run, &newest);
            std::printf("{\"run\":%" PRIu64 ",\"newest\":%" PRIu64 ",\"datagrams\":%" PRIu64 ",\"slices\":%" PRIu64
                        ",\"packed\":%" PRIu64 ",\"reduced\":%" PRIu64 ",\"suspect\":%" PRIu64 ",\"events\":%" PRIu64 ",\"lost\":%" PRIu64
                        ",\"overruns\":%" PRIu64 ",\"pieces\":%" PRIu64 ",\"late\":%" PRIu64
                        ",\"duplicates\":%" PRIu64 ",\"bad\":%" PRIu64 ",\"socket_drops\":%" PRIu64
                        ",\"spare_words\":%" PRIu64 ",\"stale_slices\":%" PRIu64 ",\"stale_lines\":%" PRIu64
                        ",\"flatten_active\":%" PRIu64 ",\"flattened\":%" PRIu64 ",\"saturated\":%" PRIu64
                        ",\"iq_active\":%" PRIu64 ",\"iq_estimates\":%" PRIu64 ",\"iq_imbalance_estimates\":%" PRIu64 ",\"iq_imbalance_restarts\":%" PRIu64 ",\"iq_dc\":[%.3f,%.3f],\"iq_gain\":%.6f"
                        ",\"iq_cross\":%.6f}\n",
                        run, newest, h->datagrams, h->slices, h->packed, h->reduced, h->suspect, h->events, h->lost, h->overruns,
                        h->pieces,
                        h->late, h->duplicates,
                        h->bad, h->socket_drops, h->spare_words, h->stale_slices, h->stale_lines, h->flatten_active,
                        h->flattened, h->saturated, h->iq_active, h->iq_estimates, h->iq_imbalance_estimates, h->iq_imbalance_restarts,
                        int64_t(h->iq_dc_i_milli[0]) / 1e3,
                        int64_t(h->iq_dc_q_milli[0]) / 1e3, 1 + int64_t(h->iq_gain_ppb[0]) / 1e9,
                        int64_t(h->iq_cross_ppb[0]) / 1e9);
            std::fflush(stdout);
        }
    } catch (const std::exception &e) {
        std::fprintf(stderr, "w1700k-stream: %s\n", e.what());
        return 1;
    }
    return 0;
}
