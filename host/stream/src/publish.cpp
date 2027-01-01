// SPDX-License-Identifier: MIT
#include "publish.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <stdexcept>

#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#include "convert.h"

namespace {

constexpr unsigned kChunk = 16;            // slots per job
constexpr uint64_t kHorizon = 1024;        // a slot this far behind the newest completion received is overdue
// An overdue slot is given this long to arrive before it counts as lost: on a busy host a receive
// thread can be kept off its CPU for tens of milliseconds while the others run on, and what it
// then delivers is late, not lost; and the two halves of a split stream leave the unit by different
// paths (at 320 Msps on a 5 Gbit/s link each was seen 0.035 s behind at worst over five minutes,
// and 0.14 s and 0.21 s while the unit's senders still shared their CPUs). A slot is given up at
// once when the newest completion is half the receive ring ahead of it, before its place there is
// written again.
//
// That is the longest it is waited for. Every slot behind a missing one waits with it, so one lost
// slice held the whole stream back for this long: a quarter of a second in which nothing is
// published, which a display shows as a stall [measured: one or two a minute at 160 Msps on a busy
// host, each with slices counted lost just after]. So the wait follows what late slices need: the
// longest an overdue slot that did arrive was waited for in the last two windows of kLateWindowNs,
// half as much again, and kLateFloorNs. A run begins at kLateNs and comes down as its slices show
// how late they come; a slice that arrives after it was given up puts the wait back to kLateNs.
constexpr uint64_t kLateNs = 250000000;
constexpr uint64_t kLateFloorNs = 20000000;
constexpr uint64_t kLateWindowNs = 10000000000;
constexpr uint64_t kIdleNs = 5000000;      // nothing new for this long: publish what has arrived
constexpr uint64_t kReportNs = 100000000;  // heartbeat and counters

template <class T> void store(T *p, T v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
template <class T> T load(const T *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }

}  // namespace

// ---- the shared ring ------------------------------------------------------------------------------

SharedRing::SharedRing(const std::string &name, unsigned slices) : name_(name)
{
    if (name.size() < 2 || name[0] != '/' || name.find('/', 1) != std::string::npos)
        throw std::runtime_error("the shared-memory name must look like /w1700k-stream, not " + name);
    if (!slices || (slices & (slices - 1))) throw std::runtime_error("the ring must hold a power of two slices");
    size_t old_bytes = 0;
    if (w1700k_stream_header *old = w1700k_stream_open(name.c_str(), 0, &old_bytes, nullptr)) {
        const uint64_t pid = old->service_pid;
        const bool alive = w1700k_stream_alive(old) && kill(pid_t(pid), 0) == 0;
        munmap(old, old_bytes);
        if (alive) throw std::runtime_error("another w1700k-stream (pid " + std::to_string(pid) + ") serves " + name);
    }
    shm_unlink(name.c_str());  // a stopped service's object: consumers still mapping it keep their copy

    const uint64_t tags = W1700K_STREAM_HEADER_BYTES;
    const uint64_t samples = tags + ((uint64_t(slices) * 8 + 4095) & ~uint64_t(4095));
    bytes_ = size_t(samples + uint64_t(slices) * W1700K_STREAM_SLICE * 4);
    const int fd = shm_open(name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0 && errno == EEXIST) {
        // Still there after the unlink above: not ours to remove. In /dev/shm, which is sticky,
        // that is an object another user made under the name. Its consumers would refuse it
        // (w1700k_stream_open); the service says why it cannot start instead.
        struct stat st;
        const bool known = stat(("/dev/shm" + name).c_str(), &st) == 0;
        throw std::runtime_error(name + " exists and is not this user's to replace" +
                                 (known && st.st_uid != geteuid() ? " (it belongs to user " + std::to_string(st.st_uid) + ")" : "") +
                                 ": have it removed (/dev/shm" + name + "), or give the service and its consumers "
                                 "another name (--name)");
    }
    if (fd < 0) throw std::runtime_error("shm_open " + name + ": " + std::strerror(errno));
    if (ftruncate(fd, off_t(bytes_))) {
        const std::string why = std::strerror(errno);
        close(fd);
        shm_unlink(name.c_str());
        throw std::runtime_error("sizing " + name + ": " + why);
    }
    void *p = mmap(nullptr, bytes_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) {
        shm_unlink(name.c_str());
        throw std::runtime_error("mapping " + name + ": " + std::strerror(errno));
    }
    header_ = static_cast<w1700k_stream_header *>(p);
    header_->version = W1700K_STREAM_VERSION;
    header_->header_bytes = W1700K_STREAM_HEADER_BYTES;
    header_->slice_samples = W1700K_STREAM_SLICE;
    header_->ring_slices = slices;
    header_->tags_offset = tags;
    header_->samples_offset = samples;
    header_->total_bytes = bytes_;
    header_->service_pid = uint64_t(getpid());
    store(&header_->heartbeat_ns, w1700k_stream_now_ns());
}

void SharedRing::ready()
{
    store(&header_->heartbeat_ns, w1700k_stream_now_ns());
    store(&header_->magic, W1700K_STREAM_MAGIC);  // last: a consumer that sees it sees the layout
}

SharedRing::~SharedRing()
{
    if (!header_) return;
    store(&header_->heartbeat_ns, uint64_t(0));  // consumers still mapping it see the service gone
    shm_unlink(name_.c_str());
    munmap(header_, bytes_);
}

// ---- the publisher --------------------------------------------------------------------------------

// A run of a correction job's input samples: `count` sample words, or as many zeros.
struct Span {
    const uint32_t *words;
    unsigned count;
};

struct Publisher::Worker {
    std::thread thread;
    FlattenRun flatten, flatten2;    // the second for a two-channel run's other channel
    std::vector<Slot> kinds;
    std::vector<Span> spans;         // a correction job's input samples, in order
    std::vector<int16_t *> targets;  // ... and where each of its sample slots' output goes (nullptr: lost)
    // The DC and I/Q correction's look at the spectrum (iqfix.h IqSums::signal): one transform of
    // IqSums::kBins samples now and then, in place, on a plan of the worker's own.
    fftwf_complex *spec = nullptr;
    fftwf_plan spec_plan = nullptr;
    float window[IqSums::kBins], power[IqSums::kBins];
    Worker()
    {
        for (unsigned k = 0; k < IqSums::kBins; ++k)
            window[k] = float(0.5 - 0.5 * std::cos(2 * M_PI * (k + 0.5) / IqSums::kBins));
        spec = fftwf_alloc_complex(IqSums::kBins);
        if (!spec) throw std::bad_alloc();
        std::lock_guard<std::mutex> lock(fftw_planner());
        spec_plan = fftwf_plan_dft_1d(int(IqSums::kBins), spec, spec, FFTW_FORWARD, FFTW_ESTIMATE);
        if (!spec_plan) {
            fftwf_free(spec);
            throw std::runtime_error("FFTW could not plan the DC and I/Q correction's transform");
        }
    }
    ~Worker()
    {
        {
            std::lock_guard<std::mutex> lock(fftw_planner());
            if (spec_plan) fftwf_destroy_plan(spec_plan);
        }
        fftwf_free(spec);
    }
    Worker(const Worker &) = delete;
    Worker &operator=(const Worker &) = delete;
};

Publisher::Publisher(const SampleRing &raw, Ingest &ingest, w1700k_stream_header *out, unsigned workers)
    : raw_(raw), ingest_(ingest), out_(out), worker_count_(std::max(1u, workers))
{
}

void Publisher::start()
{
    if (scheduler_.joinable()) return;
    for (unsigned i = 0; i < worker_count_; ++i) workers_.push_back(std::make_unique<Worker>());
    for (auto &w : workers_) w->thread = std::thread([this, p = w.get()] { work(*p); });
    scheduler_ = std::thread([this] { schedule(); });
}

Publisher::~Publisher()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    work_ready_.notify_all();
    job_done_.notify_all();
    if (scheduler_.joinable()) scheduler_.join();
    for (auto &w : workers_)
        if (w->thread.joinable()) w->thread.join();
}

const Flatten *Publisher::correction() const
{
    if (!load(&out_->flatten)) return nullptr;
    const uint64_t rate = load(&out_->radio_sample_rate);
    if (!rate || load(&out_->radio_capture_rate) != rate || load(&out_->radio_filter_hz) != rate) return nullptr;
    return Flatten::for_rate(double(rate));
}

void Publisher::publish_position(uint64_t run, uint64_t newest, unsigned channels)
{
    const uint64_t seq = load(&out_->position_seq);
    store(&out_->position_seq, seq + 1);
    std::atomic_thread_fence(std::memory_order_release);
    store(&out_->run, run);
    store(&out_->newest, newest);
    store(&out_->run_channels, uint64_t(channels));
    store(&out_->position_seq, seq + 2);
}

void Publisher::report()
{
    const Ingest::Stats s = ingest_.stats();
    store(&out_->datagrams, s.datagrams);
    store(&out_->bytes, s.bytes);
    store(&out_->slices, s.slices);
    store(&out_->packed, s.packed);
    store(&out_->reduced, s.reduced);
    store(&out_->suspect, s.suspect);
    store(&out_->events, s.events);
    store(&out_->pieces, s.pieces);
    store(&out_->bad, s.bad);
    store(&out_->late, s.late);
    store(&out_->before_start, s.before_start);
    store(&out_->duplicates, s.duplicates);
    store(&out_->socket_drops, s.socket_drops);
    store(&out_->spare_words, s.spare_words);
    store(&out_->stale_slices, s.stale_slices);
    store(&out_->stale_lines, s.stale_lines);
    store(&out_->lost, lost_.load());
    store(&out_->overruns, overruns_.load());
    store(&out_->flattened, flattened_.load());
    store(&out_->saturated, saturated_.load());
    store(&out_->received, s.newest);
    store(&out_->run_started_ns, uint64_t(s.run_started * 1e9));
    store(&out_->last_any_ns, uint64_t(s.last_any * 1e9));
    store(&out_->iq_estimates, iq_[0].estimates());
    store(&out_->iq_imbalance_estimates, iq_[0].imbalance_estimates());
    store(&out_->iq_imbalance_restarts, iq_[0].restarts());
    for (unsigned c = 0; c < W1700K_STREAM_MAX_CHANNELS; ++c) {
        const IqParams p = iq_[c].params();
        store(&out_->iq_dc_i_milli[c], uint64_t(int64_t(std::lround(double(p.dc_i) * 1e3))));
        store(&out_->iq_dc_q_milli[c], uint64_t(int64_t(std::lround(double(p.dc_q) * 1e3))));
        store(&out_->iq_gain_ppb[c], uint64_t(int64_t(std::llround((double(p.gain) - 1) * 1e9))));
        store(&out_->iq_cross_ppb[c], uint64_t(int64_t(std::llround(double(p.cross) * 1e9))));
    }
    store(&out_->heartbeat_ns, w1700k_stream_now_ns());
}

// One thread walks the receive ring in order: a slot is resolved when its completion (samples or
// an event) is in, or when it is given up as lost: kHorizon newer ones have been in for the wait
// that late slices now need (at most kLateNs, above)
// (one wait covers every slot that was overdue when it began), or half the ring is newer.
// Whole chunks of resolved
// slots go to the workers, with one more resolved slot after them when the correction needs
// samples beyond the chunk; an idle stream's tail goes as it is. Finished chunks are published in
// order.
void Publisher::schedule()
{
    uint64_t run = 0, resolved = 0, dispatched = 0, published = 0, sequence = 0, next_publish = 0;
    uint64_t seen_newest = 0, seen_at = 0, reported = 0, restarts = load(&out_->restart_requests);
    uint64_t late_since = 0, late_newest = 0;  // the wait for overdue slots: its start, and the newest then
    // How long an overdue slot is waited for now (late_wait), from the longest such waits that ended
    // in the slot's arrival in this window and the one before (late_seen), and what the receiver had
    // counted as arriving too late when it was last looked at (late_count).
    uint64_t late_wait = kLateNs, late_seen[2] = {kLateNs, kLateNs}, late_window = 0, late_count = 0;
    bool late_out = false;                  // the wait under way has run out: what follows it did not arrive in it
    auto late_again = [&](uint64_t t) {     // back to the longest wait: a run's start, or a slice that came after its wait
        late_seen[0] = late_seen[1] = late_wait = kLateNs;
        late_window = t;
    };
    const Flatten *active = nullptr;
    bool iq_active = false;
    // A run is of one channel or of two, as the control said when it began; a change of that word
    // makes the next completion a new run's first, so that no run is of both.
    auto wanted_channels = [&] { return load(&out_->radio_channels) == 2 ? 2u : 1u; };
    unsigned channels = 1, wanted = wanted_channels();
    for (;;) {
        const uint64_t t = w1700k_stream_now_ns();
        if (t - reported >= kReportNs) {
            report();
            reported = t;
        }
        const uint64_t requests = load(&out_->restart_requests);
        const unsigned now_wanted = wanted_channels();
        if (requests != restarts || now_wanted != wanted) {
            restarts = requests;
            wanted = now_wanted;
            ingest_.restart_run();
        }

        const Ingest::Position p = ingest_.position();
        if (p.run != run) {
            // A new stream: the old one's chunks finish and are published, then it starts over.
            std::unique_lock<std::mutex> lock(mutex_);
            job_done_.wait(lock, [&] { return stopping_ || (jobs_.empty() && !busy_); });
            if (stopping_) return;
            for (auto it = done_.find(next_publish); it != done_.end(); it = done_.find(next_publish)) {
                published = it->second.last;
                done_.erase(it);
                ++next_publish;
            }
            lock.unlock();
            if (run) publish_position(run, published, channels);
            run = p.run;
            for (IqEstimator &e : iq_) e.reset();  // a new stream starts from no correction
            channels = wanted;
            resolved = dispatched = published = 0;
            seen_newest = 0;
            late_since = 0;
            late_again(t);
            late_count = ingest_.stats().late;
            publish_position(run, 0, channels);
        }
        if (p.newest != seen_newest) {
            seen_newest = p.newest;
            seen_at = t;
        }
        const bool idle = t - seen_at > kIdleNs;

        // The newest completion is further ahead than either ring holds: nothing between here and
        // there can still be published, and whoever reads the shared ring has been lapped. They
        // are lost in one step. The loop below would get there a slot at a time, which for an
        // index that is wrong by 2^39 is days of one CPU, deaf to a request to stop (the receiver
        // no longer files such an index, ingest.cpp; this does not rely on it).
        const uint64_t reach = std::max<uint64_t>(raw_.capacity_slices(), load(&out_->ring_slices));
        if (p.newest > resolved + 2 * reach) {
            std::unique_lock<std::mutex> lock(mutex_);
            if (resolved > dispatched) {  // what is in and settled goes out first
                jobs_.push_back(Job{sequence++, run, dispatched, resolved, active, true, channels, iq_active});
                dispatched = resolved;
                work_ready_.notify_one();
            }
            job_done_.wait(lock, [&] { return stopping_ || (jobs_.empty() && !busy_); });
            if (stopping_) return;
            for (auto it = done_.find(next_publish); it != done_.end(); it = done_.find(next_publish)) {
                done_.erase(it);
                ++next_publish;
            }
            lock.unlock();
            const uint64_t to = p.newest - raw_.capacity_slices() / 2;
            lost_ += to - dispatched;
            resolved = dispatched = published = to;
            late_since = 0;
            publish_position(run, published, channels);
        }

        if (t - late_window >= kLateWindowNs) {  // the wait follows the last two windows' late arrivals
            const uint64_t late = ingest_.stats().late;
            if (late != late_count) {            // some came after they were given up: the wait was too short
                late_count = late;
                late_again(t);
            } else {
                late_seen[1] = late_seen[0];
                late_seen[0] = 0;
                late_window = t;
                const uint64_t seen = std::max(late_seen[0], late_seen[1]);
                late_wait = std::min(kLateNs, std::max(kLateFloorNs, seen + seen / 2 + kLateFloorNs));
            }
        }
        bool overdue = false;
        while (resolved < p.newest) {
            const uint64_t tag = raw_.tag(resolved);
            if (tag == SampleRing::tag_of(run, resolved) || tag == SampleRing::event_tag_of(run, resolved)) {
                if (late_since && !late_out) {  // the overdue slot the wait was for has come: this is how late
                    late_seen[0] = std::max(late_seen[0], t - late_since);
                    late_since = 0;
                }
                ++resolved;
                continue;
            }
            if (p.newest <= resolved + kHorizon) break;
            if (p.newest > resolved + raw_.capacity_slices() / 2) {  // too far behind to wait for
                late_out = true;  // and not come: a slot that follows it filed is not the one the wait was for
                ++resolved;
                continue;
            }
            overdue = true;
            if (!late_since) {
                late_since = t;
                late_newest = p.newest;
                late_out = false;
            }
            if (t - late_since < late_wait) break;
            if (late_newest > resolved + kHorizon) {  // overdue for the whole wait: lost
                late_out = true;
                ++resolved;
                continue;
            }
            late_since = t;  // it fell overdue during the last wait: its own begins
            late_newest = p.newest;
            late_out = false;
            break;
        }
        if (!overdue) late_since = 0;

        const Flatten *f = correction();
        if (f != active) {  // what applies, as soon as it changes
            active = f;
            store(&out_->flatten_active, uint64_t(f != nullptr));
            store(&out_->flatten_rate, f ? uint64_t(f->rate()) : uint64_t(0));
        }
        const bool iq = load(&out_->iq_correct) != 0;
        if (iq != iq_active) {
            iq_active = iq;
            store(&out_->iq_active, uint64_t(iq));
        }
        bool waiting = true;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (stopping_) return;
            while (jobs_.size() + busy_ < 2 * worker_count_) {
                Job job{sequence, run, dispatched, 0, f, false, channels, iq_active};
                if (resolved >= dispatched + kChunk + (f ? 1 : 0)) {
                    job.last = dispatched + kChunk;
                } else if (idle && resolved > dispatched) {
                    job.last = resolved;
                    job.flush = true;
                } else {
                    break;
                }
                jobs_.push_back(job);
                ++sequence;
                dispatched = job.last;
                waiting = false;
                work_ready_.notify_one();
            }
            bool moved = false;
            for (auto it = done_.find(next_publish); it != done_.end(); it = done_.find(next_publish)) {
                published = it->second.last;
                done_.erase(it);
                ++next_publish;
                moved = true;
            }
            if (moved) {
                lock.unlock();
                publish_position(run, published, channels);
                continue;
            }
            if (waiting) job_done_.wait_for(lock, std::chrono::microseconds(200));
        }
    }
}

void Publisher::work(Worker &w)
{
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            work_ready_.wait(lock, [&] { return stopping_ || !jobs_.empty(); });
            if (stopping_) return;
            job = jobs_.front();
            jobs_.pop_front();
            ++busy_;
        }
        process(w, job);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            --busy_;
            done_[job.sequence] = job;
        }
        job_done_.notify_all();
    }
}

Publisher::Slot Publisher::classify(uint64_t run, uint64_t index, bool) const
{
    const uint64_t tag = raw_.tag(index);
    if (tag == SampleRing::tag_of(run, index)) return Slot::Data;
    if (tag == SampleRing::event_tag_of(run, index)) return Slot::Event;
    return Slot::Lost;
}

// A lost slot whose place in the receive ring holds a later completion of the run: it may have
// arrived and been overwritten before it was published.
bool Publisher::overrun(uint64_t run, uint64_t index) const
{
    const uint64_t tag = raw_.tag(index) & ~(uint64_t(1) << 63);
    return (tag >> 40) == run && (tag & ((uint64_t(1) << 40) - 1)) > index + 1;
}

void Publisher::process(Worker &w, const Job &job)
{
    uint64_t *tags = w1700k_stream_tags(out_);
    const uint64_t mask = out_->ring_slices - 1;
    auto claim = [&](uint64_t index) {
        __atomic_store_n(&tags[index & mask], uint64_t(0), __ATOMIC_RELAXED);
        std::atomic_thread_fence(std::memory_order_release);
    };
    auto finish = [&](uint64_t index, uint64_t kind) {
        __atomic_store_n(&tags[index & mask], w1700k_stream_tag(job.run, index) | kind, __ATOMIC_RELEASE);
    };

    w.kinds.resize(job.last - job.first);
    for (uint64_t s = job.first; s < job.last; ++s) w.kinds[s - job.first] = classify(job.run, s, job.flush);

    if (!job.flatten) {
        uint64_t lost = 0, overruns = 0;
        for (uint64_t s = job.first; s < job.last; ++s) {
            Slot &kind = w.kinds[s - job.first];
            if (kind == Slot::Event) {
                finish(s, W1700K_STREAM_TAG_EVENT);
                continue;
            }
            if (kind == Slot::Data) {
                claim(s);
                if (job.channels == 2)
                    words_to_int16_2ch(raw_.slice(s), kSliceSamples / 4, w1700k_stream_channel(out_, s, 0, 2),
                                       w1700k_stream_channel(out_, s, 1, 2));
                else
                    words_to_int16(raw_.slice(s), kSliceSamples, w1700k_stream_slice(out_, s));
                if (raw_.tag(s) == SampleRing::tag_of(job.run, s)) {
                    if (!job.iq) finish(s, 0);
                    continue;
                }
                kind = Slot::Lost;
            }
            finish(s, W1700K_STREAM_TAG_LOST);  // never arrived, or overwritten while being copied
            ++lost;
            if (overrun(job.run, s)) ++overruns;
        }
        if (job.iq) {  // the slots copied whole are corrected, then published
            correct_iq(w, job, w.kinds);
            for (uint64_t s = job.first; s < job.last; ++s)
                if (w.kinds[s - job.first] == Slot::Data) finish(s, 0);
        }
        if (lost) lost_ += lost;
        if (overruns) overruns_ += overruns;
        return;
    }

    // The correction: the chunk's samples with kDelay before and after it. Events take no sample
    // time (skipped); lost completions and anything before the run or not yet arrived are zeros.
    // The samples are never laid out as one array: each transform block is filled from the receive
    // ring and its outputs rounded straight into the shared ring, so a worker's working set is the
    // block (16 KiB), not the job's samples twice over as floats.
    // A two-channel run is corrected a channel at a time, each as a stream of its own: a slot
    // holds S sample times, sample time t of it at words C * t (two channels: beat t / 2, where
    // both channels' samples of that time are). Every count below is even, so the two-channel
    // path moves whole beats.
    static_assert(Flatten::kDelay % 2 == 0 && Flatten::kBlock % 2 == 0 && Flatten::kFft % 2 == 0 && kSliceSamples % 4 == 0,
                  "two channels are converted a beat (two sample times) at a time");
    const unsigned D = Flatten::kDelay, C = job.channels == 2 ? 2 : 1, S = kSliceSamples / C;
    auto words_of = [&](uint64_t s, Slot kind) { return kind == Slot::Data ? raw_.slice(s) : nullptr; };
    w.spans.clear();
    w.targets.clear();
    {
        // before: walk back over the slots that hold samples (an event holds none)
        unsigned need = D;
        const size_t at = w.spans.size();
        for (uint64_t s = job.first; need && s-- > 0;) {
            const Slot kind = classify(job.run, s, false);
            if (kind == Slot::Event) continue;
            const unsigned take = std::min(need, S);
            need -= take;
            const uint32_t *words = words_of(s, kind);
            w.spans.push_back({words ? words + C * (S - take) : nullptr, take});
        }
        if (need) w.spans.push_back({nullptr, need});  // before the run's first slot
        std::reverse(w.spans.begin() + at, w.spans.end());
    }
    size_t n = 0;
    for (uint64_t s = job.first; s < job.last; ++s) {
        const Slot kind = w.kinds[s - job.first];
        if (kind == Slot::Event) continue;
        w.spans.push_back({words_of(s, kind), S});
        if (kind == Slot::Data) claim(s);
        w.targets.push_back(kind == Slot::Data ? w1700k_stream_slice(out_, s) : nullptr);
        n += S;
    }
    {
        unsigned need = D;
        for (uint64_t s = job.last; need && s < job.last + 4; ++s) {
            const Slot kind = classify(job.run, s, false);
            if (kind == Slot::Event) continue;
            const unsigned take = std::min(need, S);
            w.spans.push_back({words_of(s, kind), take});
            need -= take;
        }
        if (need) w.spans.push_back({nullptr, need});  // not in yet
    }

    // Overlap-save (flatten.h): block j takes inputs [j, j + kFft) of the n + 2 kDelay laid out
    // above and gives outputs [j, j + kBlock), output t centred on input t + kDelay.
    uint64_t clipped = 0;
    size_t span = 0, offset = 0;  // where input j is
    fftwf_complex *const block = w.flatten.block(), *const block2 = w.flatten2.block();
    for (size_t j = 0; j < n; j += Flatten::kBlock) {
        size_t filled = 0, sp = span, off = offset;
        while (filled < Flatten::kFft && sp < w.spans.size()) {
            const Span &a = w.spans[sp];
            const unsigned take = unsigned(std::min<size_t>(Flatten::kFft - filled, a.count - off));
            if (!a.words) {
                std::memset(block[filled], 0, take * sizeof(fftwf_complex));
                if (C == 2) std::memset(block2[filled], 0, take * sizeof(fftwf_complex));
            } else if (C == 2) {
                words_to_float_2ch(a.words + 2 * off, take / 2, block[filled], block2[filled]);
            } else {
                words_to_float(a.words + off, take, block[filled]);
            }
            filled += take;
            off += take;
            if (off == a.count) {
                ++sp;
                off = 0;
            }
        }
        if (filled < Flatten::kFft) {
            std::memset(block[filled], 0, (Flatten::kFft - filled) * sizeof(fftwf_complex));
            if (C == 2) std::memset(block2[filled], 0, (Flatten::kFft - filled) * sizeof(fftwf_complex));
        }
        for (size_t step = Flatten::kBlock; step && span < w.spans.size();) {  // input j + kBlock, for the next block
            const size_t take = std::min<size_t>(step, w.spans[span].count - offset);
            step -= take;
            offset += take;
            if (offset == w.spans[span].count) {
                ++span;
                offset = 0;
            }
        }
        w.flatten.filter(*job.flatten);
        if (C == 2) w.flatten2.filter(*job.flatten);
        const float *y = block[Flatten::kTaps - 1], *y2 = block2[Flatten::kTaps - 1];
        for (size_t at = j, left = std::min<size_t>(Flatten::kBlock, n - j); left;) {
            const size_t slot = at / S, o = at % S, take = std::min<size_t>(left, S - o);
            if (int16_t *dst = w.targets[slot]) {
                clipped += floats_to_int16(y, unsigned(2 * take), dst + 2 * o);
                if (C == 2) clipped += floats_to_int16(y2, unsigned(2 * take), dst + 2 * (S + o));  // channel 1's place
            }
            y += 2 * take;
            y2 += 2 * take;
            at += take;
            left -= take;
        }
    }

    if (job.iq) correct_iq(w, job, w.kinds);
    uint64_t lost = 0, overruns = 0, flat = 0;
    for (uint64_t s = job.first; s < job.last; ++s) {
        const Slot kind = w.kinds[s - job.first];
        if (kind == Slot::Event) {
            finish(s, W1700K_STREAM_TAG_EVENT);
        } else if (kind == Slot::Data && raw_.tag(s) == SampleRing::tag_of(job.run, s)) {
            finish(s, W1700K_STREAM_TAG_FLAT);
            ++flat;
        } else {
            finish(s, W1700K_STREAM_TAG_LOST);  // never arrived, or overwritten while it was read
            ++lost;
            if (overrun(job.run, s)) ++overruns;
        }
    }
    if (lost) lost_ += lost;
    if (overruns) overruns_ += overruns;
    if (flat) flattened_ += flat;
    if (clipped) saturated_ += clipped;
}

void Publisher::correct_iq(Worker &w, const Job &job, const std::vector<Slot> &kinds)
{
    const unsigned C = job.channels == 2 ? 2 : 1, S = kSliceSamples / C;
    IqParams p[W1700K_STREAM_MAX_CHANNELS];
    IqSums sums[W1700K_STREAM_MAX_CHANNELS];
    for (unsigned c = 0; c < C; ++c) p[c] = iq_[c].params();
    uint64_t clipped = 0;
    for (uint64_t s = job.first; s < job.last; ++s) {
        if (kinds[s - job.first] != Slot::Data) continue;
        for (unsigned c = 0; c < C; ++c) {
            int16_t *x = C == 2 ? w1700k_stream_channel(out_, s, c, 2) : w1700k_stream_slice(out_, s);
            if (s % 4 == 0) sums[c].add(x, S);  // as they came: the estimate is of the radio's own
            if (s % 64 == 0) {                  // and the spectrum: does a signal stand out of the noise
                for (unsigned k = 0; k < IqSums::kBins; ++k) {
                    w.spec[k][0] = w.window[k] * x[2 * k];
                    w.spec[k][1] = w.window[k] * x[2 * k + 1];
                }
                fftwf_execute(w.spec_plan);
                for (unsigned k = 0; k < IqSums::kBins; ++k) w.power[k] = w.spec[k][0] * w.spec[k][0] + w.spec[k][1] * w.spec[k][1];
                sums[c].add_spectrum(w.power);
            }
            clipped += iq_apply(p[c], x, S);
        }
    }
    for (unsigned c = 0; c < C; ++c)
        if (sums[c].n) iq_[c].add(sums[c]);
    if (clipped) saturated_ += clipped;
}
