/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * SoapySDR driver for ESPIQ devices (PLAN.md 8), receive and transmit (half duplex: one stream at a time).
 *
 * Mapping: sample rates are the stream's continuous profiles, gain is in dB from cdB, everything is learned from the
 * device's capabilities. Snapshot and loop profiles are not offered: SoapySDR applications expect an endless stream.
 * The transmit gain is the level: 0 dB is full scale at the lowest setting of the output stage.
 *
 * Threads: libespiq is not thread safe, so every call to it holds dev_mutex_. While a stream runs, reader_ calls
 * espiq_rx_poll() and queues the samples; setters take the mutex between two polls. queue_mutex_ is only ever taken
 * inside dev_mutex_, never the other way round. During a transmit stream reader_ keeps the device informed that the
 * host is alive and collects its reports; writeStream() sends from the application's thread.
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
constexpr size_t TX_MTU = 8192;      /* at most: large writes use USB best; the fastest profile needs them */
constexpr double TX_SECONDS = 0.15;       /* samples on their way to the antenna: delay against safety */
constexpr double TX_SECONDS_UART = 0.25;  /* the bridge and its driver hold up to 50 ms of them */
/* The end of a stream comes behind all samples the device still holds: up to 0.9 s at 921600 baud. */
constexpr int END_MS = 2000;
constexpr auto RETUNE_WINDOW = std::chrono::milliseconds(300);   /* a gap this soon after a retune belongs to it */

struct Band { double min, max; };
struct Profile { uint16_t id; double rate, usable; uint8_t formats; };

struct Block {
    uint64_t index;              /* of the first sample, counted from the last start */
    double rate;
    bool gap;                    /* samples are missing before this block */
    std::vector<int16_t> iq;
    size_t used;                 /* samples already read */
};

std::string text(const uint8_t *p, size_t n) { return std::string(reinterpret_cast<const char *>(p), n); }

class Items {
public:
    explicit Items(uint8_t sid) : sid_(sid) { espiq_iw_init(&w_, buf_, sizeof buf_); }
    Items &u8(uint16_t key, uint8_t v) { espiq_iw_begin(&w_, key, sid_); espiq_iw_u8(&w_, v); return end(); }
    Items &u16(uint16_t key, uint16_t v) { espiq_iw_begin(&w_, key, sid_); espiq_iw_u16(&w_, v); return end(); }
    Items &i32(uint16_t key, int32_t v) { espiq_iw_begin(&w_, key, sid_); espiq_iw_i32(&w_, v); return end(); }
    Items &u64(uint16_t key, uint64_t v) { espiq_iw_begin(&w_, key, sid_); espiq_iw_u64(&w_, v); return end(); }
    const uint8_t *data() const { return buf_; }
    size_t size() const { return w_.len; }

private:
    Items &end() { espiq_iw_end(&w_); return *this; }
    uint8_t sid_;
    uint8_t buf_[128];
    espiq_iw_t w_;
};

/* One direction of the device. The capabilities never change; the settings below them need settings_mutex_. */
struct Side {
    bool exists = false;
    uint8_t sid = 0;
    std::vector<Band> bands;
    std::vector<Profile> profiles;
    SoapySDR::Range gain{0, 0};
    bool agc = false;
    double full_scale = 32768;                /* of 16-bit samples */
    int ci8_scale = 256;                      /* ci8 to the scale of ci16; ci10 is brought to that by libespiq */

    uint64_t freq = 0;
    int32_t gain_cdb = 0;
    bool gain_mode = false;
    uint16_t profile_id = 0;
    uint8_t format = 0;
    bool as_float = true;                     /* the application's stream format */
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
        if (r == ESPIQ_E_BAUD) throw std::runtime_error("ESPIQ: the port cannot do this baud rate");
        if (r) throw std::runtime_error("ESPIQ: no device found (" + std::to_string(r) + ")");
        try {
            info_ = describe(dev_);
            const auto format = args.find("format");
            if (format != args.end())
                wanted_ = 1u << (format->second == "ci8"    ? ESPIQ_FMT_CI8
                                 : format->second == "ci10" ? ESPIQ_FMT_CI10
                                                             : ESPIQ_FMT_CI16);
            read_caps();
            for (Side &d : side_)
                if (d.exists) select_profile(d, d.profiles.front());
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
    size_t getNumChannels(const int dir) const override { return side(dir).exists ? 1 : 0; }
    bool getFullDuplex(const int, const size_t) const override { return false; }
    std::vector<std::string> listAntennas(const int dir, const size_t) const override
    {
        return {dir == SOAPY_SDR_TX ? "TX" : "RX"};
    }
    std::string getAntenna(const int dir, const size_t) const override { return dir == SOAPY_SDR_TX ? "TX" : "RX"; }

    /* ---------- gain ---------- */
    std::vector<std::string> listGains(const int dir, const size_t) const override
    {
        return {dir == SOAPY_SDR_TX ? "DIG" : "RF"};
    }
    bool hasGainMode(const int dir, const size_t) const override { return side(dir).agc; }
    void setGainMode(const int dir, const size_t, const bool automatic) override
    {
        if (side(dir).agc) set(Items(side(dir).sid).u8(ESPIQ_KEY_GAIN_MODE, automatic), "gain mode");
    }
    bool getGainMode(const int dir, const size_t) const override
    {
        return cached([&] { return side(dir).gain_mode; });
    }
    void setGain(const int dir, const size_t, const std::string &, const double db) override
    {
        const SoapySDR::Range &r = existing(dir).gain;
        const int32_t v = static_cast<int32_t>(std::lround(std::min(std::max(db, r.minimum()), r.maximum()) * 100));
        set(Items(side(dir).sid).i32(ESPIQ_KEY_GAIN, v), "gain");
    }
    /* One element per direction. SoapySDR's own overall gain starts at 0 dB and never goes below: wrong for transmit.
     * */
    void setGain(const int dir, const size_t ch, const double db) override { setGain(dir, ch, "", db); }
    double getGain(const int dir, const size_t ch) const override { return getGain(dir, ch, ""); }
    SoapySDR::Range getGainRange(const int dir, const size_t) const override { return side(dir).gain; }
    double getGain(const int dir, const size_t, const std::string &) const override
    {
        return cached([&] { return side(dir).gain_cdb / 100.0; });
    }
    SoapySDR::Range getGainRange(const int dir, const size_t, const std::string &) const override
    {
        return side(dir).gain;
    }

    /* ---------- frequency ---------- */
    std::vector<std::string> listFrequencies(const int, const size_t) const override { return {"RF"}; }
    using SoapySDR::Device::setFrequency;
    using SoapySDR::Device::getFrequency;
    using SoapySDR::Device::getFrequencyRange;
    void setFrequency(const int dir, const size_t, const std::string &name, const double hz,
                      const SoapySDR::Kwargs &) override
    {
        if (name != "RF") throw std::runtime_error("ESPIQ: no frequency component " + name);
        set(Items(existing(dir).sid).u64(ESPIQ_KEY_FREQ, static_cast<uint64_t>(std::llround(hz))), "frequency",
            true);
    }
    double getFrequency(const int dir, const size_t, const std::string &) const override
    {
        return cached([&] { return static_cast<double>(side(dir).freq); });
    }
    SoapySDR::RangeList getFrequencyRange(const int dir, const size_t, const std::string &) const override
    {
        SoapySDR::RangeList l;
        for (const Band &b : side(dir).bands) l.emplace_back(b.min, b.max);
        return l;
    }

    /* ---------- frequency correction: one crystal for both directions ----------
     * ppm: the error of the crystal, positive if it is fast, as other drivers take it. FREQ_CORR counts the other way
     * round. */
    bool hasFrequencyCorrection(const int, const size_t) const override { return true; }
    void setFrequencyCorrection(const int, const size_t, const double ppm) override
    {
        const int32_t ppb = static_cast<int32_t>(std::lround(-1000 * ppm));
        set(Items(ESPIQ_SCOPE_DEVICE).i32(ESPIQ_KEY_FREQ_CORR, ppb), "frequency correction", true);
    }
    double getFrequencyCorrection(const int, const size_t) const override
    {
        return cached([&] { return corr_ppb_ ? corr_ppb_ / -1000.0 : 0.0; });
    }

    /* ---------- sample rate = profile ---------- */
    std::vector<double> listSampleRates(const int dir, const size_t) const override
    {
        std::vector<double> l;
        for (const Profile &p : side(dir).profiles) l.push_back(p.rate);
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
    void setSampleRate(const int dir, const size_t, const double rate) override
    {
        /* Of profiles with the same rate: the one with the format asked for (device argument format=ci16, ci8 or
         * ci10), else the first one. */
        const auto nearer = [rate, this](const Profile &a, const Profile &b) {
            const double da = std::fabs(a.rate - rate), db = std::fabs(b.rate - rate);
            if (da != db) return da < db;
            const bool fa = (a.formats & wanted_) != 0, fb = (b.formats & wanted_) != 0;
            return fa && !fb;
        };
        Side &d = existing(dir);
        const Profile &p = *std::min_element(d.profiles.begin(), d.profiles.end(), nearer);
        if (std::fabs(p.rate - rate) > 1)
            SoapySDR::logf(SOAPY_SDR_WARNING, "ESPIQ: no profile with %.0f Sa/s, using %.0f", rate, p.rate);
        select_profile(d, p);
    }
    double getSampleRate(const int dir, const size_t) const override
    {
        return cached([&] { return profile(side(dir)).rate; });
    }
    double getBandwidth(const int dir, const size_t) const override
    {
        return cached([&] { return profile(side(dir)).usable; });
    }

    /* ---------- stream ---------- */
    std::vector<std::string> getStreamFormats(const int, const size_t) const override
    {
        return {SOAPY_SDR_CS16, SOAPY_SDR_CF32};
    }
    std::string getNativeStreamFormat(const int dir, const size_t, double &full_scale) const override
    {
        full_scale = side(dir).full_scale;
        return SOAPY_SDR_CS16;
    }
    size_t getStreamMTU(SoapySDR::Stream *stream) const override
    {
        const Side &d = *reinterpret_cast<const Side *>(stream);
        if (&d != &side_[SOAPY_SDR_TX]) return MTU;
        /* Whole frames: a short one behind them takes as much of the device's memory as a long one. */
        const size_t frame = espiq_tx_frame_samples(dev_, cached([&] { return d.format; }));
        return frame > TX_MTU ? TX_MTU : TX_MTU - TX_MTU % frame;
    }

    SoapySDR::Stream *setupStream(const int dir, const std::string &format, const std::vector<size_t> &channels,
                                  const SoapySDR::Kwargs &) override
    {
        Side &d = existing(dir);
        if (channels.size() > 1 || (!channels.empty() && channels[0] != 0))
            throw std::runtime_error("ESPIQ: one channel only");
        if (format != SOAPY_SDR_CS16 && format != SOAPY_SDR_CF32)
            throw std::runtime_error("ESPIQ: format " + format + " is not supported");
        d.as_float = format == SOAPY_SDR_CF32;
        return reinterpret_cast<SoapySDR::Stream *>(&d);
    }
    void closeStream(SoapySDR::Stream *stream) override
    {
        if (active_ == reinterpret_cast<Side *>(stream)) stop();
    }

    int activateStream(SoapySDR::Stream *stream, const int flags, const long long, const size_t count) override
    {
        if (flags & SOAPY_SDR_HAS_TIME) return SOAPY_SDR_NOT_SUPPORTED;
        Side *const d = reinterpret_cast<Side *>(stream);
        if (reader_.joinable()) {
            if (!failed_ && running_) {
                if (active_ == d) return 0;
                SoapySDR::log(SOAPY_SDR_ERROR, "ESPIQ: half duplex, the other direction is running");
                return SOAPY_SDR_NOT_SUPPORTED;
            }
            stop();                            /* a stream that ended or failed */
        }
        active_ = d;
        if (d == &side_[SOAPY_SDR_TX]) return start_tx();
        {
            Lock lock(*this);
            {
                std::lock_guard<std::mutex> q(queue_mutex_);
                queue_.clear();
                queued_ = 0;
            }
            failed_ = false;
            rx_count_ = flags & SOAPY_SDR_END_BURST ? count : 0;
            if (!restore() || !begin_rx()) return SOAPY_SDR_STREAM_ERROR;
        }
        running_ = true;
        reader_ = std::thread([this] { read_loop(); });
        return 0;
    }

    int deactivateStream(SoapySDR::Stream *stream, const int, const long long) override
    {
        if (active_ == reinterpret_cast<Side *>(stream)) stop();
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
        const Side &rx = side_[SOAPY_SDR_RX];
        size_t done = 0;
        flags = SOAPY_SDR_HAS_TIME;
        time_ns = SoapySDR::ticksToTimeNs(static_cast<long long>(queue_.front().index + queue_.front().used),
                                          queue_.front().rate);
        const double rate = queue_.front().rate;
        uint64_t next = queue_.front().index + queue_.front().used;
        while (done < want && !queue_.empty() && !queue_.front().gap) {
            Block &b = queue_.front();
            /* one time stamp per call: what comes behind a gap or at another rate waits for the next one */
            if (b.index + b.used != next || b.rate != rate) break;
            const size_t n = std::min(want - done, b.iq.size() / 2 - b.used);
            const int16_t *in = b.iq.data() + 2 * b.used;
            if (rx.as_float) {
                float *out = static_cast<float *>(buffs[0]) + 2 * done;
                for (size_t k = 0; k < 2 * n; k++) out[k] = static_cast<float>(in[k] / rx.full_scale);
            } else {
                std::memcpy(static_cast<int16_t *>(buffs[0]) + 2 * done, in, 4 * n);
            }
            done += n;
            next += n;
            b.used += n;
            queued_ -= n;
            if (2 * b.used == b.iq.size()) queue_.pop_front();
        }
        return static_cast<int>(done);
    }

    int writeStream(SoapySDR::Stream *stream, const void *const *buffs, const size_t count, int &flags, const long long,
                    const long timeout_us) override
    {
        const Side &d = *reinterpret_cast<Side *>(stream);
        if (&d != &side_[SOAPY_SDR_TX] || active_ != &d) return SOAPY_SDR_STREAM_ERROR;
        if (flags & SOAPY_SDR_HAS_TIME) return SOAPY_SDR_NOT_SUPPORTED;
        if (failed_ || !running_) return SOAPY_SDR_STREAM_ERROR;
        const auto end = std::chrono::steady_clock::now() + std::chrono::microseconds(timeout_us);
        size_t n = std::min(count, TX_MTU);
        uint8_t raw[4 * TX_MTU];
        size_t done = 0;
        int converted = -1;                         /* format of raw: a new rate can change it */
        for (;;) {
            Lock lock(*this);
            const espiq_tx_status_t *s = espiq_tx_status(dev_);
            const uint8_t format = s->format;
            const size_t frame = espiq_tx_frame_samples(dev_, format), step = espiq_format_step(format);
            if (!done && n > frame) n -= n % frame;          /* the application comes back with the rest */
            if (n > 1 && !done) n -= n % step;               /* a single sample gets a zero behind it */
            if (format != converted) to_device(d, buffs[0], n, converted = format, raw);
            const long k = espiq_tx_write(dev_, raw + espiq_format_bytes(format, static_cast<uint32_t>(done)),
                                          static_cast<uint32_t>(n - done + (n - done) % step), 2);
            if (k < 0) return SOAPY_SDR_STREAM_ERROR;
            done = std::min(n, done + static_cast<size_t>(k));
            /* Between two bursts the device plays zeros, which is no underflow. */
            if (k > 0 && quiet_until_ == UINT64_MAX) quiet_until_ = s->sent - static_cast<uint64_t>(k);
            if (done == n && (flags & SOAPY_SDR_END_BURST) && n == count) {
                finish_prebuffer(format);
                quiet_until_ = UINT64_MAX;
            }
            if (done == n || !espiq_tx_active(dev_) || std::chrono::steady_clock::now() >= end) break;
        }
        return done ? static_cast<int>(done) : failed_ ? SOAPY_SDR_STREAM_ERROR : SOAPY_SDR_TIMEOUT;
    }

    /* Reports samples that came too late (the antenna got zeros instead). */
    int readStreamStatus(SoapySDR::Stream *stream, size_t &, int &flags, long long &, const long timeout_us) override
    {
        if (reinterpret_cast<Side *>(stream) != &side_[SOAPY_SDR_TX]) return SOAPY_SDR_NOT_SUPPORTED;
        flags = 0;
        std::unique_lock<std::mutex> q(queue_mutex_);
        if (!arrived_.wait_for(q, std::chrono::microseconds(timeout_us), [this] { return underrun_ || failed_; }))
            return SOAPY_SDR_TIMEOUT;
        if (failed_) return SOAPY_SDR_STREAM_ERROR;
        underrun_ = false;
        return SOAPY_SDR_UNDERFLOW;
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

    Side &side(int dir) { return side_[dir == SOAPY_SDR_TX ? SOAPY_SDR_TX : SOAPY_SDR_RX]; }
    const Side &side(int dir) const { return side_[dir == SOAPY_SDR_TX ? SOAPY_SDR_TX : SOAPY_SDR_RX]; }

    /* For everything that changes the device. */
    Side &existing(int dir)
    {
        Side &d = side(dir);
        if (!d.exists) throw std::runtime_error("ESPIQ: the device cannot transmit");
        return d;
    }

    Side *side_with(uint8_t sid)
    {
        for (Side &d : side_)
            if (d.exists && d.sid == sid) return &d;
        return nullptr;
    }

    static const Profile &profile(const Side &d)
    {
        for (const Profile &p : d.profiles)
            if (p.id == d.profile_id) return p;
        return d.profiles.at(0);
    }

    void read_caps()
    {
        uint8_t buf[1024];
        size_t n;
        int32_t level[2][2] = {{32768, 128}, {32768, 128}};   /* full scale by direction and format */
        if (espiq_get_info(dev_, buf, sizeof buf, &n)) throw std::runtime_error("ESPIQ: no capabilities");
        espiq_ir_t r;
        espiq_item_t it;
        espiq_ir_init(&r, buf, n);
        while (espiq_ir_next(&r, &it)) {
            const uint8_t *v = it.value;
            if (it.scope != ESPIQ_SID_RX && it.scope != ESPIQ_SID_TX) continue;
            const int dir = it.scope == ESPIQ_SID_TX ? SOAPY_SDR_TX : SOAPY_SDR_RX;
            Side &d = side_[dir];
            d.exists = true;
            d.sid = it.scope;
            if (it.key == ESPIQ_CAP_FREQ_RANGE && it.len >= 16)
                d.bands.push_back({static_cast<double>(espiq_get_u64(v)), static_cast<double>(espiq_get_u64(v + 8))});
            if (it.key == ESPIQ_CAP_PROFILE && it.len >= ESPIQ_PROFILE_LEN && espiq_get_u32(v + 15) == 0)
                d.profiles.push_back({espiq_get_u16(v),
                                      static_cast<double>(espiq_get_u32(v + 2)) / espiq_get_u32(v + 6),
                                      static_cast<double>(espiq_get_u32(v + 10)), v[14]});
            if (it.key == ESPIQ_CAP_GAIN && it.len >= 17) {
                const auto db = [v](int at) { return static_cast<int32_t>(espiq_get_u32(v + at)) / 100.0; };
                d.gain = SoapySDR::Range(db(0), db(4), db(8));
                d.agc = v[16] != 0;
            }
            if (it.key == ESPIQ_CAP_LEVEL && it.len >= 5 && v[0] < 2)
                level[dir][v[0]] = static_cast<int32_t>(espiq_get_u32(v + 1));
        }
        for (int dir = 0; dir < 2; dir++) {
            Side &d = side_[dir];
            d.exists = d.exists && !d.bands.empty() && !d.profiles.empty();
            d.full_scale = level[dir][ESPIQ_FMT_CI16];
            d.ci8_scale = static_cast<int>(std::lround(d.full_scale / level[dir][ESPIQ_FMT_CI8]));
        }
        if (!side_[SOAPY_SDR_RX].exists) throw std::runtime_error("ESPIQ: no continuous receive profile");
    }

    /* The richest format the profile has; the queue is 16 bit either way. */
    void select_profile(Side &d, const Profile &p)
    {
        const uint8_t usable = p.formats & wanted_ ? p.formats & wanted_ : p.formats;
        const uint8_t format = usable & (1u << ESPIQ_FMT_CI16)   ? ESPIQ_FMT_CI16
                               : usable & (1u << ESPIQ_FMT_CI10) ? ESPIQ_FMT_CI10
                                                                 : ESPIQ_FMT_CI8;
        set(Items(d.sid).u16(ESPIQ_KEY_PROFILE, p.id).u8(ESPIQ_KEY_FORMAT, format), "sample rate");
    }

    /* SET with the effective values kept. What the device cannot change while a stream runs, it gets between a stop and
     * a new start (PROTOCOL.md 6.3); the other threads wait for dev_mutex_ meanwhile. */
    void set(const Items &items, const char *what, bool retune = false)
    {
        Lock lock(*this);
        uint8_t out[1024];
        size_t n = 0;
        uint16_t st = 0;
        /* first of all: the answer to SET would replace the settings remembered here with the defaults */
        if (!restore()) throw std::runtime_error(std::string("ESPIQ: ") + what + " not accepted: no answer");
        /* Before SET: samples from after the gap can arrive while it waits for the reply. */
        if (retune) retune_until_ = std::chrono::steady_clock::now() + RETUNE_WINDOW;
        int r = espiq_set(dev_, items.data(), items.size(), out, sizeof out, &n, &st);
        const bool sending = espiq_tx_active(dev_);
        const bool restart = !r && st == ESPIQ_ST_STATE && (sending || espiq_rx_active(dev_));
        if (restart) {
            r = espiq_stop(dev_, &st);
            if (!r) r = sending ? espiq_tx_poll(dev_, END_MS) : espiq_rx_poll(dev_, END_MS);
            if (!r) r = espiq_set(dev_, items.data(), items.size(), out, sizeof out, &n, &st);
        }
        if (!r && !st) remember(out, n);     /* before the start: the reserve of begin_tx() has to fit the new rate */
        if (restart && !(sending ? begin_tx() : begin_rx()))
            throw std::runtime_error("ESPIQ: the stream did not start again");
        if (r || st)
            throw std::runtime_error(std::string("ESPIQ: ") + what + " not accepted: " +
                                     (r ? "no answer" : espiq_status_name(st)));
    }

    /* dev_mutex_ held. After a restart the device has its defaults (PROTOCOL.md 2.3), and a stream that broke off may
     * have been one: all settings again. */
    bool restore()
    {
        if (!forgotten_) return true;
        std::vector<Items> all;
        {
            std::lock_guard<std::mutex> l(settings_mutex_);
            all.push_back(Items(ESPIQ_SCOPE_DEVICE).i32(ESPIQ_KEY_FREQ_CORR, corr_ppb_));
            for (const Side &d : side_)
                if (d.exists)
                    all.push_back(Items(d.sid).u16(ESPIQ_KEY_PROFILE, d.profile_id).u8(ESPIQ_KEY_FORMAT, d.format)
                                      .u64(ESPIQ_KEY_FREQ, d.freq).u8(ESPIQ_KEY_GAIN_MODE, d.gain_mode)
                                      .i32(ESPIQ_KEY_GAIN, d.gain_cdb));
        }
        uint8_t out[1024];
        size_t n = 0;
        uint16_t st = 0;
        if (espiq_stop(dev_, &st)) return false;
        for (const Items &i : all)
            if (espiq_set(dev_, i.data(), i.size(), out, sizeof out, &n, &st) || st) return false;
        forgotten_ = false;
        return true;
    }

    /* The settings in the answer to SET */
    void remember(const uint8_t *out, size_t n)
    {
        std::lock_guard<std::mutex> l(settings_mutex_);
        espiq_ir_t ir;
        espiq_item_t it;
        espiq_ir_init(&ir, out, n);
        while (espiq_ir_next(&ir, &it)) {
            if (it.scope == ESPIQ_SCOPE_DEVICE && it.key == ESPIQ_KEY_FREQ_CORR && it.len >= 4)
                corr_ppb_ = static_cast<int32_t>(espiq_get_u32(it.value));
            Side *const to = side_with(it.scope);
            if (!to) continue;
            Side &d = *to;
            if (it.key == ESPIQ_KEY_FREQ && it.len >= 8) d.freq = espiq_get_u64(it.value);
            if (it.key == ESPIQ_KEY_GAIN && it.len >= 4) d.gain_cdb = static_cast<int32_t>(espiq_get_u32(it.value));
            if (it.key == ESPIQ_KEY_GAIN_MODE && it.len >= 1) d.gain_mode = it.value[0] != 0;
            if (it.key == ESPIQ_KEY_FORMAT && it.len >= 1) d.format = it.value[0];
            if (it.key == ESPIQ_KEY_PROFILE && it.len >= 2) d.profile_id = espiq_get_u16(it.value);
        }
    }

    /* From libespiq, dev_mutex_ held. */
    void on_samples(uint64_t index, const void *samples, uint32_t n)
    {
        const espiq_rx_status_t *s = espiq_rx_status(dev_);
        Block b{index, static_cast<double>(s->rate_num) / s->rate_den, false, std::vector<int16_t>(2 * n), 0};
        if (s->format == ESPIQ_FMT_CI8) {
            const int8_t *in = static_cast<const int8_t *>(samples);
            for (size_t k = 0; k < b.iq.size(); k++)
                b.iq[k] = static_cast<int16_t>(in[k] * side_[SOAPY_SDR_RX].ci8_scale);
        } else if (s->format == ESPIQ_FMT_CI10) {
            espiq_ci10_unpack(samples, n, b.iq.data());
        } else {
            std::memcpy(b.iq.data(), samples, 4u * n);
        }
        /* A retune leaves an expected gap: the time stamp shows it. Any other one is an overflow. */
        if (have_index_ && index != next_ && std::chrono::steady_clock::now() > retune_until_) b.gap = true;
        have_index_ = true;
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

    /* dev_mutex_ held */
    bool begin_rx()
    {
        uint16_t st = 0;
        have_index_ = false;
        const int r = espiq_rx_start(dev_, rx_count_, [](void *c, uint64_t i, const void *s, uint32_t k) {
            static_cast<SoapyESPIQ *>(c)->on_samples(i, s, k);
        }, this, &st);
        if (r || st) SoapySDR::logf(SOAPY_SDR_ERROR, "ESPIQ: start failed: %d, %s", r, espiq_status_name(st));
        return !r && !st;
    }

    /* ---------- transmit ---------- */

    /* The application's samples as device samples. */
    static void to_device(const Side &d, const void *in, size_t n, uint8_t format, uint8_t *raw)
    {
        const bool narrow = format == ESPIQ_FMT_CI8;
        const double scale = narrow ? d.full_scale / d.ci8_scale : d.full_scale;
        const long lo = narrow ? -128 : -32768, hi = narrow ? 127 : 32767;
        int16_t pair[4] = {};                       /* of ci10 */
        for (size_t k = 0; k < 2 * n; k++) {
            long v;
            if (d.as_float) v = std::lround(static_cast<const float *>(in)[k] * scale);
            else if (narrow)
                v = std::lround(static_cast<double>(static_cast<const int16_t *>(in)[k]) / d.ci8_scale);
            else v = static_cast<const int16_t *>(in)[k];
            v = std::min(std::max(v, lo), hi);
            if (narrow) raw[k] = static_cast<uint8_t>(static_cast<int8_t>(v));
            else if (format == ESPIQ_FMT_CI16) espiq_put_u16(raw + 2 * k, static_cast<uint16_t>(v));
            else {
                pair[k % 4] = static_cast<int16_t>(v);
                if (k % 4 == 3 || k + 1 == 2 * n) espiq_ci10_pack(pair, 2, raw + k / 4 * 5);
            }
        }
    }

    /* A burst that is shorter than the device's prebuffer would never start: zeros behind it. dev_mutex_ held. */
    void finish_prebuffer(uint8_t format)
    {
        const espiq_tx_status_t *s = espiq_tx_status(dev_);
        static const uint8_t zeros[1024] = {};
        while (s->state == ESPIQ_STATE_PREBUF && s->sent < prebuf_)
            if (espiq_tx_write(dev_, zeros, espiq_format_samples(format, sizeof zeros), 100) <= 0) return;
    }

    /* dev_mutex_ held */
    bool begin_tx()
    {
        uint16_t st = 0;
        espiq_tx_start_t start = {};
        start.fill = start.prebuf = prebuf_ = static_cast<uint32_t>(
            profile(side_[SOAPY_SDR_TX]).rate * (espiq_baud(dev_) ? TX_SECONDS_UART : TX_SECONDS));
        const int r = espiq_tx_start(dev_, &start, &st);
        if (r || st) SoapySDR::logf(SOAPY_SDR_ERROR, "ESPIQ: start failed: %d, %s", r, espiq_status_name(st));
        return !r && !st;
    }

    int start_tx()
    {
        Lock lock(*this);
        failed_ = false;
        underrun_ = false;
        quiet_until_ = 0;
        if (!restore() || !begin_tx()) return SOAPY_SDR_STREAM_ERROR;
        running_ = true;
        reader_ = std::thread([this] { report_loop(); });
        return 0;
    }

    void report_loop()
    {
        uint64_t seen = 0, played = 0;
        while (running_) {
            while (waiting_ && running_) std::this_thread::sleep_for(std::chrono::microseconds(50));
            {
                std::lock_guard<std::mutex> l(dev_mutex_);
                const int r = espiq_tx_poll(dev_, 0);
                const espiq_tx_status_t *s = espiq_tx_status(dev_);
                std::lock_guard<std::mutex> q(queue_mutex_);
                if (s->underrun > seen && played >= quiet_until_) underrun_ = true;
                seen = s->underrun;               /* a new start counts from 0 */
                played = s->play;
                if (r || !espiq_tx_active(dev_)) {
                    if (running_) SoapySDR::log(SOAPY_SDR_ERROR, "ESPIQ: the transmit stream was lost");
                    failed_ = forgotten_ = true;
                    running_ = false;
                }
            }
            arrived_.notify_all();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    /* Everything written goes out before the end. */
    void stop_tx()
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        for (;;) {
            Lock lock(*this);
            const espiq_tx_status_t *s = espiq_tx_status(dev_);
            if (!espiq_tx_active(dev_)) return;
            finish_prebuffer(s->format);
            if (s->play >= s->sent || std::chrono::steady_clock::now() > end) break;
            espiq_tx_poll(dev_, 2);
        }
        uint16_t st;
        Lock lock(*this);
        espiq_stop(dev_, &st);
        espiq_tx_poll(dev_, END_MS);
    }

    void read_loop()
    {
        int silent = 0;
        while (running_) {
            while (waiting_ && running_) std::this_thread::sleep_for(std::chrono::microseconds(50));
            std::lock_guard<std::mutex> l(dev_mutex_);
            if (!running_) break;
            const uint64_t before = espiq_rx_status(dev_)->received;
            const int r = espiq_rx_poll(dev_, 5);
            const espiq_rx_status_t *s = espiq_rx_status(dev_);
            silent = s->received == before ? silent + 1 : 0;
            const bool ended = !espiq_rx_active(dev_);
            /* 6.2: silence means a lost device; 400 polls are 2 s */
            if (r || silent > 400 || (ended && s->state != ESPIQ_STATE_ENDED)) {
                SoapySDR::log(SOAPY_SDR_ERROR, "ESPIQ: the stream was lost");
                std::lock_guard<std::mutex> q(queue_mutex_);
                failed_ = forgotten_ = true;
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
        if (active_ == &side_[SOAPY_SDR_TX]) { stop_tx(); active_ = nullptr; return; }
        active_ = nullptr;
        uint16_t st;
        Lock lock(*this);
        if (!espiq_rx_active(dev_)) return;
        espiq_stop(dev_, &st);
        espiq_rx_poll(dev_, END_MS);           /* the queued samples and the final report */
    }

    espiq_dev_t *dev_ = nullptr;
    mutable std::mutex dev_mutex_;
    mutable std::atomic<int> waiting_{0};
    SoapySDR::Kwargs info_;
    unsigned wanted_ = 0;                      /* format bits asked for; 0: any */
    Side side_[2];                             /* by SoapySDR direction */
    int32_t corr_ppb_ = 0;                    /* needs settings_mutex_ */
    mutable std::mutex settings_mutex_;
    std::atomic<Side *> active_{nullptr};      /* whose stream runs */

    std::thread reader_;
    std::atomic<bool> running_{false}, failed_{false};
    bool underrun_ = false;                    /* queue_mutex_ */
    std::atomic<bool> forgotten_{false};       /* the device may have lost its settings */
    uint64_t quiet_until_ = 0;                 /* no underflow before this index; dev_mutex_ */
    uint32_t prebuf_ = 0;
    uint64_t rx_count_ = 0;                    /* these four: dev_mutex_ */
    bool have_index_ = false;
    std::chrono::steady_clock::time_point retune_until_{};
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
            const SoapySDR::Kwargs k = describe(d);
            known[p] = known[k.at("port")] = k;      /* the port's name gains the baud rate it was found at */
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
