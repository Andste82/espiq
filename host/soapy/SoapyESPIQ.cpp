/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * SoapySDR driver for ESPIQ devices (PLAN.md 8), receive only so far.
 *
 * Mapping: sample rates are the stream's continuous profiles, gain is in dB from cdB, everything is learned from the
 * device's capabilities. Snapshot profiles are not offered: SoapySDR applications expect an endless stream.
 *
 * Threads: libespiq is not thread safe, so every call to it holds dev_mutex_. While a stream runs, reader_ calls
 * espiq_rx_poll() and queues the samples; setters take the mutex between two polls. queue_mutex_ is only ever taken
 * inside dev_mutex_, never the other way round.
 */
#include <SoapySDR/Device.hpp>
#include <SoapySDR/Errors.hpp>
#include <SoapySDR/Formats.hpp>
#include <SoapySDR/Logger.hpp>
#include <SoapySDR/Registry.hpp>
#include <SoapySDR/Time.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "espiq/espiq.h"
#include "espiq/items.h"
#include "espiq/proto.h"

namespace {

constexpr double QUEUE_SECONDS = 1.0;     /* older samples are dropped if the application does not read */
constexpr size_t MTU = 1024;
constexpr auto RETUNE_WINDOW = std::chrono::milliseconds(300);   /* a gap this soon after a retune belongs to it */

struct Band { double min, max, def; };
struct Profile { uint16_t id; double rate, usable; uint8_t formats; bool experimental; std::string name; };
struct Gain { double min, max, step, def; };

struct Block {
    uint64_t index;              /* of the first sample, in the time of its epoch */
    double rate;
    bool gap;                    /* samples are missing before this block */
    std::vector<int16_t> iq;
    size_t used;                 /* samples already read */
};

std::string text(const uint8_t *p, size_t n) { return std::string(reinterpret_cast<const char *>(p), n); }

class Items {
public:
    Items() { espiq_iw_init(&w_, buf_, sizeof buf_); }
    Items &u8(uint16_t key, uint8_t v) { espiq_iw_begin(&w_, key, 0); espiq_iw_u8(&w_, v); return end(); }
    Items &u16(uint16_t key, uint16_t v) { espiq_iw_begin(&w_, key, 0); espiq_iw_u16(&w_, v); return end(); }
    Items &i32(uint16_t key, int32_t v) { espiq_iw_begin(&w_, key, 0); espiq_iw_i32(&w_, v); return end(); }
    Items &u64(uint16_t key, uint64_t v) { espiq_iw_begin(&w_, key, 0); espiq_iw_u64(&w_, v); return end(); }
    const uint8_t *data() const { return buf_; }
    size_t size() const { return w_.len; }

private:
    Items &end() { espiq_iw_end(&w_); return *this; }
    uint8_t buf_[128];
    espiq_iw_t w_;
};

SoapySDR::Kwargs describe(espiq_dev_t *d)
{
    SoapySDR::Kwargs k;
    uint8_t items[1024];
    size_t n;
    k["driver"] = "espiq";
    k["port"] = espiq_port(d);
    if (espiq_get_info(d, items, sizeof items, &n)) return k;
    espiq_ir_t r;
    espiq_item_t it;
    espiq_ir_init(&r, items, n);
    while (espiq_ir_next(&r, &it)) {
        if (it.key == ESPIQ_INFO_SERIAL) k["serial"] = text(it.value, it.len);
        if (it.key == ESPIQ_INFO_FW) k["firmware"] = text(it.value, it.len);
    }
    k["label"] = "ESPIQ " + k["serial"];
    return k;
}

class SoapyESPIQ : public SoapySDR::Device {
public:
    explicit SoapyESPIQ(const SoapySDR::Kwargs &args)
    {
        const auto port = args.find("port");
        const int r = espiq_open(&dev_, port == args.end() ? nullptr : port->second.c_str());
        if (r == ESPIQ_E_BUSY) throw std::runtime_error("ESPIQ: the device is in use by another program");
        if (r) throw std::runtime_error("ESPIQ: no device found (" + std::to_string(r) + ")");
        try {
            info_ = describe(dev_);
            const auto format = args.find("format");
            if (format != args.end())
                wanted_ = 1u << (format->second == "ci8" ? ESPIQ_FMT_CI8 : ESPIQ_FMT_CI16);
            uint16_t st;
            espiq_rx_stop(dev_, 0, &st);       /* whatever an earlier host left running (PROTOCOL.md 2.3) */
            read_caps();
            select_profile(profiles_.front(), 0);
        } catch (...) {
            espiq_close(dev_);
            throw;
        }
    }

    ~SoapyESPIQ() override
    {
        stop();
        espiq_close(dev_);
    }

    /* ---------- identification ---------- */
    std::string getDriverKey() const override { return "ESPIQ"; }
    std::string getHardwareKey() const override { return "ESPIQ"; }
    SoapySDR::Kwargs getHardwareInfo() const override { return info_; }
    size_t getNumChannels(const int dir) const override { return dir == SOAPY_SDR_RX ? 1 : 0; }
    bool getFullDuplex(const int, const size_t) const override { return false; }
    std::vector<std::string> listAntennas(const int, const size_t) const override { return {"RX"}; }
    std::string getAntenna(const int, const size_t) const override { return "RX"; }

    /* ---------- gain ---------- */
    std::vector<std::string> listGains(const int, const size_t) const override
    {
        return gains_.empty() ? std::vector<std::string>{} : std::vector<std::string>{"RF"};
    }
    bool hasGainMode(const int, const size_t) const override { return agc_; }
    void setGainMode(const int, const size_t, const bool automatic) override
    {
        set(Items().u8(ESPIQ_KEY_GAIN_MODE, automatic), 0, "gain mode");
    }
    bool getGainMode(const int, const size_t) const override { return cached([this] { return gain_mode_; }); }
    using SoapySDR::Device::setGain;
    using SoapySDR::Device::getGain;
    using SoapySDR::Device::getGainRange;
    void setGain(const int, const size_t, const std::string &, const double db) override
    {
        const SoapySDR::Range r = gain_range();
        const double v = std::min(std::max(db, r.minimum()), r.maximum());
        set(Items().i32(ESPIQ_KEY_GAIN, static_cast<int32_t>(std::lround(v * 100))), 0, "gain");
    }
    double getGain(const int, const size_t, const std::string &) const override
    {
        return cached([this] { return gain_cdb_ / 100.0; });
    }
    SoapySDR::Range getGainRange(const int, const size_t, const std::string &) const override { return gain_range(); }

    /* ---------- frequency ---------- */
    std::vector<std::string> listFrequencies(const int, const size_t) const override { return {"RF"}; }
    using SoapySDR::Device::setFrequency;
    using SoapySDR::Device::getFrequency;
    using SoapySDR::Device::getFrequencyRange;
    void setFrequency(const int, const size_t, const std::string &name, const double hz,
                      const SoapySDR::Kwargs &) override
    {
        if (name != "RF") throw std::runtime_error("ESPIQ: no frequency component " + name);
        set(Items().u64(ESPIQ_KEY_FREQ, static_cast<uint64_t>(std::llround(hz))), 0, "frequency", true);
    }
    double getFrequency(const int, const size_t, const std::string &) const override
    {
        return cached([this] { return static_cast<double>(freq_); });
    }
    SoapySDR::RangeList getFrequencyRange(const int, const size_t, const std::string &) const override
    {
        SoapySDR::RangeList l;
        for (const Band &b : bands_) l.emplace_back(b.min, b.max);
        return l;
    }

    /* ---------- sample rate = profile ---------- */
    std::vector<double> listSampleRates(const int, const size_t) const override
    {
        std::vector<double> l;
        for (const Profile &p : profiles_) l.push_back(p.rate);
        std::sort(l.begin(), l.end());
        l.erase(std::unique(l.begin(), l.end()), l.end());
        return l;
    }
    SoapySDR::RangeList getSampleRateRange(const int dir, const size_t ch) const override
    {
        SoapySDR::RangeList l;
        for (const double r : listSampleRates(dir, ch)) l.emplace_back(r, r);
        return l;
    }
    void setSampleRate(const int, const size_t, const double rate) override
    {
        /* Of profiles with the same rate: the one with the format asked for (device argument format=ci16 or ci8), else
         * the proven one. */
        const auto nearer = [rate, this](const Profile &a, const Profile &b) {
            const double da = std::fabs(a.rate - rate), db = std::fabs(b.rate - rate);
            if (da != db) return da < db;
            const bool fa = (a.formats & wanted_) != 0, fb = (b.formats & wanted_) != 0;
            return fa != fb ? fa : a.experimental < b.experimental;
        };
        const Profile &p = *std::min_element(profiles_.begin(), profiles_.end(), nearer);
        if (std::fabs(p.rate - rate) > 1)
            SoapySDR::logf(SOAPY_SDR_WARNING, "ESPIQ: no profile with %.0f Sa/s, using %.0f", rate, p.rate);
        select_profile(p, ESPIQ_SET_ALLOW_RESTART);
    }
    double getSampleRate(const int, const size_t) const override
    {
        return cached([this] { return profile().rate; });
    }
    double getBandwidth(const int, const size_t) const override
    {
        return cached([this] { return profile().usable; });
    }

    /* ---------- stream ---------- */
    std::vector<std::string> getStreamFormats(const int, const size_t) const override
    {
        return {SOAPY_SDR_CS16, SOAPY_SDR_CF32};
    }
    std::string getNativeStreamFormat(const int, const size_t, double &full_scale) const override
    {
        full_scale = full_scale_;
        return SOAPY_SDR_CS16;
    }
    size_t getStreamMTU(SoapySDR::Stream *) const override { return MTU; }

    SoapySDR::Stream *setupStream(const int dir, const std::string &format, const std::vector<size_t> &channels,
                                  const SoapySDR::Kwargs &) override
    {
        if (dir != SOAPY_SDR_RX) throw std::runtime_error("ESPIQ: receive only");
        if (channels.size() > 1 || (!channels.empty() && channels[0] != 0))
            throw std::runtime_error("ESPIQ: one channel only");
        if (format != SOAPY_SDR_CS16 && format != SOAPY_SDR_CF32)
            throw std::runtime_error("ESPIQ: format " + format + " is not supported");
        float_ = format == SOAPY_SDR_CF32;
        return reinterpret_cast<SoapySDR::Stream *>(this);
    }
    void closeStream(SoapySDR::Stream *) override { stop(); }

    int activateStream(SoapySDR::Stream *, const int flags, const long long, const size_t count) override
    {
        if (flags & SOAPY_SDR_HAS_TIME) return SOAPY_SDR_NOT_SUPPORTED;
        if (reader_.joinable()) {
            if (!failed_ && running_) return 0;
            stop();                            /* a stream that ended or failed */
        }
        uint16_t st = 0;
        {
            Lock lock(*this);
            {
                std::lock_guard<std::mutex> q(queue_mutex_);
                queue_.clear();
                queued_ = 0;
            }
            have_index_ = false;
            failed_ = false;
            const uint64_t n = flags & SOAPY_SDR_END_BURST ? count : 0;
            const int r = espiq_rx_start(dev_, 0, n, [](void *c, uint64_t i, const void *s, uint32_t k) {
                static_cast<SoapyESPIQ *>(c)->on_samples(i, s, k);
            }, this, &st);
            if (r || st) {
                SoapySDR::logf(SOAPY_SDR_ERROR, "ESPIQ: start failed: %d, %s", r, espiq_status_name(st));
                return SOAPY_SDR_STREAM_ERROR;
            }
        }
        running_ = true;
        reader_ = std::thread([this] { read_loop(); });
        return 0;
    }

    int deactivateStream(SoapySDR::Stream *, const int, const long long) override
    {
        stop();
        return 0;
    }

    int readStream(SoapySDR::Stream *, void *const *buffs, const size_t want, int &flags, long long &time_ns,
                   const long timeout_us) override
    {
        flags = 0;
        std::unique_lock<std::mutex> q(queue_mutex_);
        arrived_.wait_for(q, std::chrono::microseconds(timeout_us),
                          [this] { return !queue_.empty() || failed_ || !running_; });
        if (queue_.empty()) return failed_ ? SOAPY_SDR_STREAM_ERROR : SOAPY_SDR_TIMEOUT;
        if (queue_.front().gap) {              /* reported once, then the samples behind it */
            queue_.front().gap = false;
            SoapySDR::log(SOAPY_SDR_SSI, "O");   /* the usual sign; many applications show nothing themselves */
            return SOAPY_SDR_OVERFLOW;
        }
        size_t done = 0;
        flags = SOAPY_SDR_HAS_TIME;
        time_ns = SoapySDR::ticksToTimeNs(static_cast<long long>(queue_.front().index + queue_.front().used),
                                          queue_.front().rate);
        while (done < want && !queue_.empty() && !queue_.front().gap) {
            Block &b = queue_.front();
            const size_t n = std::min(want - done, b.iq.size() / 2 - b.used);
            const int16_t *in = b.iq.data() + 2 * b.used;
            if (float_) {
                float *out = static_cast<float *>(buffs[0]) + 2 * done;
                for (size_t k = 0; k < 2 * n; k++) out[k] = static_cast<float>(in[k] / full_scale_);
            } else {
                std::memcpy(static_cast<int16_t *>(buffs[0]) + 2 * done, in, 4 * n);
            }
            done += n;
            b.used += n;
            queued_ -= n;
            if (2 * b.used == b.iq.size()) queue_.pop_front();
        }
        return static_cast<int>(done);
    }

private:
    /* dev_mutex_ for setters. std::mutex is not fair: without the counter the reader would take it again at once. */
    class Lock {
    public:
        explicit Lock(const SoapyESPIQ &s) : s_(s) { s_.waiting_++; s_.dev_mutex_.lock(); s_.waiting_--; }
        ~Lock() { s_.dev_mutex_.unlock(); }
        Lock(const Lock &) = delete;
        Lock &operator=(const Lock &) = delete;

    private:
        const SoapyESPIQ &s_;
    };

    template <typename F> auto cached(F f) const -> decltype(f())
    {
        std::lock_guard<std::mutex> l(settings_mutex_);
        return f();
    }

    const Profile &profile() const
    {
        for (const Profile &p : profiles_)
            if (p.id == profile_id_) return p;
        return profiles_.front();
    }

    SoapySDR::Range gain_range() const
    {
        if (gains_.empty()) return SoapySDR::Range(0, 0);
        const double f = cached([this] { return static_cast<double>(freq_); });
        for (size_t b = 0; b < bands_.size(); b++) {
            const auto g = gains_.find(static_cast<uint8_t>(b));
            if (f >= bands_[b].min && f <= bands_[b].max && g != gains_.end())
                return SoapySDR::Range(g->second.min, g->second.max, g->second.step);
        }
        const auto all = gains_.find(ESPIQ_BAND_ALL);
        const Gain &g = all != gains_.end() ? all->second : gains_.begin()->second;
        return SoapySDR::Range(g.min, g.max, g.step);
    }

    void read_caps()
    {
        std::vector<uint8_t> buf(65536);
        size_t n;
        int32_t level[2] = {32768, 128};       /* full scale by format */
        if (espiq_get_caps(dev_, buf.data(), buf.size(), &n)) throw std::runtime_error("ESPIQ: no capabilities");
        espiq_ir_t r;
        espiq_item_t it;
        espiq_ir_init(&r, buf.data(), n);
        while (espiq_ir_next(&r, &it)) {
            const uint8_t *v = it.value;
            if (it.scope != 0) continue;       /* stream 0 is the receiver on every device so far; checked below */
            if (it.key == ESPIQ_CAP_STREAM && it.len >= 1 && v[0] != 0) throw std::runtime_error("ESPIQ: no receiver");
            if (it.key == ESPIQ_CAP_FREQ_RANGE && it.len >= 29)
                bands_.push_back({static_cast<double>(espiq_get_u64(v)), static_cast<double>(espiq_get_u64(v + 8)),
                                  static_cast<double>(espiq_get_u64(v + 16))});
            if (it.key == ESPIQ_CAP_PROFILE && it.len >= 44 && (espiq_get_u16(v + 16) & ESPIQ_PF_CONTINUOUS))
                profiles_.push_back({espiq_get_u16(v), static_cast<double>(espiq_get_u32(v + 2)) / espiq_get_u32(v + 6),
                                     static_cast<double>(espiq_get_u32(v + 10)), v[18],
                                     (espiq_get_u16(v + 16) & ESPIQ_PF_EXPERIMENTAL) != 0,
                                     text(v + 44, it.len - 44u)});
            if (it.key == ESPIQ_CAP_GAIN && it.len >= 18)
                gains_[v[0]] = {static_cast<int32_t>(espiq_get_u32(v + 1)) / 100.0,
                                static_cast<int32_t>(espiq_get_u32(v + 5)) / 100.0,
                                static_cast<int32_t>(espiq_get_u32(v + 9)) / 100.0,
                                static_cast<int32_t>(espiq_get_u32(v + 13)) / 100.0};
            if (it.key == ESPIQ_CAP_AGC && it.len >= 1) agc_ = v[0] & 1;
            if (it.key == ESPIQ_CAP_LEVEL && it.len >= 6 && v[1] < 2)
                level[v[1]] = static_cast<int32_t>(espiq_get_u32(v + 2));
        }
        full_scale_ = level[ESPIQ_FMT_CI16];
        ci8_scale_ = static_cast<int>(std::lround(full_scale_ / level[ESPIQ_FMT_CI8]));
        if (bands_.empty() || profiles_.empty()) throw std::runtime_error("ESPIQ: no continuous receive profile");
    }

    /* The richest format the profile has; the queue is 16 bit either way. */
    void select_profile(const Profile &p, uint8_t flags)
    {
        const uint8_t usable = p.formats & wanted_ ? p.formats & wanted_ : p.formats;
        const uint8_t format = usable & (1u << ESPIQ_FMT_CI16) ? ESPIQ_FMT_CI16 : ESPIQ_FMT_CI8;
        set(Items().u16(ESPIQ_KEY_PROFILE, p.id).u8(ESPIQ_KEY_FORMAT, format), flags, p.name.c_str());
    }

    /* SET with the effective values kept. A setting that needs a restart gets one: the application asked for it. */
    void set(const Items &items, uint8_t flags, const char *what, bool retune = false)
    {
        uint8_t out[1024];
        size_t n = 0;
        uint16_t st = 0;
        Lock lock(*this);
        /* Before SET: samples from after the gap can arrive while it waits for the reply. */
        if (retune) retune_until_ = std::chrono::steady_clock::now() + RETUNE_WINDOW;
        int r = espiq_set(dev_, flags, items.data(), items.size(), out, sizeof out, &n, &st);
        if (!r && st == ESPIQ_ST_RESTART_NEEDED)
            r = espiq_set(dev_, ESPIQ_SET_ALLOW_RESTART, items.data(), items.size(), out, sizeof out, &n, &st);
        if (r || st)
            throw std::runtime_error(std::string("ESPIQ: ") + what + " not accepted: " +
                                     (r ? "no answer" : espiq_status_name(st)));
        std::lock_guard<std::mutex> l(settings_mutex_);
        espiq_ir_t ir;
        espiq_item_t it;
        espiq_ir_init(&ir, out, n);
        while (espiq_ir_next(&ir, &it)) {
            if (it.scope != 0) continue;
            if (it.key == ESPIQ_KEY_FREQ && it.len >= 8) freq_ = espiq_get_u64(it.value);
            if (it.key == ESPIQ_KEY_GAIN && it.len >= 4) gain_cdb_ = static_cast<int32_t>(espiq_get_u32(it.value));
            if (it.key == ESPIQ_KEY_GAIN_MODE && it.len >= 1) gain_mode_ = it.value[0] != 0;
            if (it.key == ESPIQ_KEY_PROFILE && it.len >= 2) profile_id_ = espiq_get_u16(it.value);
        }
    }

    /* From libespiq, dev_mutex_ held. */
    void on_samples(uint64_t index, const void *samples, uint32_t n)
    {
        const espiq_rx_status_t *s = espiq_rx_status(dev_);
        Block b{index, static_cast<double>(s->rate_num) / s->rate_den, false, std::vector<int16_t>(2 * n), 0};
        if (s->format == ESPIQ_FMT_CI8) {
            const int8_t *in = static_cast<const int8_t *>(samples);
            for (size_t k = 0; k < b.iq.size(); k++) b.iq[k] = static_cast<int16_t>(in[k] * ci8_scale_);
        } else {
            std::memcpy(b.iq.data(), samples, 4u * n);
        }
        /* A retune or a restart leaves an expected gap: the time stamp shows it. Any other one is an overflow. */
        if (have_index_ && s->epoch == epoch_ && index != next_ &&
            std::chrono::steady_clock::now() > retune_until_)
            b.gap = true;
        have_index_ = true;
        epoch_ = s->epoch;
        next_ = index + n;

        std::lock_guard<std::mutex> q(queue_mutex_);
        queued_ += n;
        queue_.push_back(std::move(b));
        while (queued_ > QUEUE_SECONDS * queue_.back().rate && queue_.size() > 1) {
            queued_ -= queue_.front().iq.size() / 2 - queue_.front().used;
            queue_.pop_front();
            queue_.front().gap = true;
        }
        arrived_.notify_one();
    }

    void read_loop()
    {
        int silent = 0;
        while (running_) {
            while (waiting_ && running_) std::this_thread::sleep_for(std::chrono::microseconds(50));
            std::lock_guard<std::mutex> l(dev_mutex_);
            if (!running_) break;
            const uint64_t before = espiq_rx_status(dev_)->received;
            const uint32_t epoch = espiq_rx_status(dev_)->epoch;
            const int r = espiq_rx_poll(dev_, 5);
            const espiq_rx_status_t *s = espiq_rx_status(dev_);
            silent = s->received == before && s->epoch == epoch ? silent + 1 : 0;
            const bool ended = !espiq_rx_active(dev_);
            /* 9.4: silence means a lost device; 400 polls are 2 s */
            if (r || silent > 400 || (ended && s->state != ESPIQ_STATE_ENDED)) {
                SoapySDR::log(SOAPY_SDR_ERROR, "ESPIQ: the stream was lost");
                std::lock_guard<std::mutex> q(queue_mutex_);
                failed_ = true;
                running_ = false;
            } else if (ended) {
                std::lock_guard<std::mutex> q(queue_mutex_);
                running_ = false;
            }
        }
        arrived_.notify_all();
    }

    void stop()
    {
        if (!reader_.joinable()) return;
        {
            std::lock_guard<std::mutex> q(queue_mutex_);
            running_ = false;
        }
        reader_.join();
        uint16_t st;
        Lock lock(*this);
        if (!espiq_rx_active(dev_)) return;
        espiq_rx_stop(dev_, 0, &st);
        espiq_rx_poll(dev_, 500);              /* the queued samples and the final report */
    }

    espiq_dev_t *dev_ = nullptr;
    mutable std::mutex dev_mutex_;
    mutable std::atomic<int> waiting_{0};
    SoapySDR::Kwargs info_;
    std::vector<Band> bands_;
    std::vector<Profile> profiles_;
    std::map<uint8_t, Gain> gains_;            /* by band; ESPIQ_BAND_ALL for all others */
    bool agc_ = false;
    unsigned wanted_ = 0;                      /* format bits asked for; 0: any */
    double full_scale_ = 32768;                /* of the queue */
    int ci8_scale_ = 256;                      /* ci8 to the scale of ci16 */

    mutable std::mutex settings_mutex_;        /* effective settings */
    uint64_t freq_ = 0;
    int32_t gain_cdb_ = 0;
    bool gain_mode_ = false;
    uint16_t profile_id_ = 0;

    std::thread reader_;
    std::atomic<bool> running_{false}, failed_{false};
    bool float_ = true;
    bool have_index_ = false;                  /* these four: dev_mutex_ */
    std::chrono::steady_clock::time_point retune_until_{};
    uint32_t epoch_ = 0;
    uint64_t next_ = 0;

    std::mutex queue_mutex_;
    std::condition_variable arrived_;
    std::deque<Block> queue_;
    size_t queued_ = 0;
};

/* Applications search again while a device is open. An open port cannot be asked, so its last description is used. */
SoapySDR::KwargsList find(const SoapySDR::Kwargs &args)
{
    static std::mutex m;
    static std::map<std::string, SoapySDR::Kwargs> known;
    std::lock_guard<std::mutex> l(m);
    SoapySDR::KwargsList found;
    std::vector<std::string> ports;
    const auto port = args.find("port"), serial = args.find("serial");
    if (port != args.end()) {
        ports.push_back(port->second);
    } else {
        char paths[16][ESPIQ_PORT_LEN];
        const int n = espiq_list_ports(paths, 16);
        for (int i = 0; i < n; i++) ports.emplace_back(paths[i]);
    }
    for (const std::string &p : ports) {
        espiq_dev_t *d;
        const int r = espiq_open(&d, p.c_str());
        if (r == ESPIQ_E_OK) {
            known[p] = describe(d);
            espiq_close(d);
        } else if (r != ESPIQ_E_BUSY || !known.count(p)) {
            continue;
        }
        const SoapySDR::Kwargs &k = known[p];
        const auto s = k.find("serial");
        if (serial != args.end() && (s == k.end() || s->second != serial->second)) continue;
        found.push_back(k);
    }
    return found;
}

SoapySDR::Device *make(const SoapySDR::Kwargs &args) { return new SoapyESPIQ(args); }

const SoapySDR::Registry registration("espiq", &find, &make, SOAPY_SDR_ABI_VERSION);

}  // namespace
