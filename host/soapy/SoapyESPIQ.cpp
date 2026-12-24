/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * SoapySDR driver for ESPIQ devices (PLAN.md 8), receive and transmit (half duplex: one stream at a time).
 *
 * Mapping: sample rates are the stream's continuous profiles, gain is in dB from cdB, everything is learned from the
 * device's capabilities. Snapshot and loop profiles are not offered: SoapySDR applications expect an endless stream.
 * The transmit gain is the digital level: 0 dB is the end of the linear range.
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
constexpr size_t TX_MTU = 8192;      /* large writes use USB best; the fastest profile needs them */
constexpr double TX_SECONDS = 0.15;       /* samples on their way to the antenna: delay against safety */
constexpr double TX_SECONDS_UART = 0.25;  /* the bridge and its driver hold up to 50 ms of them */
/* The end of a stream comes behind all samples the device still holds: up to 0.9 s at 921600 baud. */
constexpr int END_MS = 2000;
constexpr double TX_LOWEST_DB = -40;      /* below, the 10-bit converter has no amplitude left */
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
    std::map<uint8_t, Gain> gains;            /* by band; ESPIQ_BAND_ALL for all others */
    bool agc = false;
    double full_scale = 32768;                /* of 16-bit samples */
    int ci8_scale = 256;                      /* ci8 to the scale of ci16 */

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
                wanted_ = 1u << (format->second == "ci8" ? ESPIQ_FMT_CI8 : ESPIQ_FMT_CI16);
            uint16_t st;
            for (uint8_t sid = 0; sid < 2; sid++)
                espiq_rx_stop(dev_, sid, &st); /* whatever an earlier host left running (PROTOCOL.md 2.3) */
            read_caps();
            read_correction();
            for (Side &d : side_)
                if (d.exists) select_profile(d, d.profiles.front(), 0);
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
        if (dir == SOAPY_SDR_TX) return {"DIG"};
        return side(dir).gains.empty() ? std::vector<std::string>{} : std::vector<std::string>{"RF"};
    }
    bool hasGainMode(const int dir, const size_t) const override { return side(dir).agc; }
    void setGainMode(const int dir, const size_t, const bool automatic) override
    {
        if (side(dir).agc) set(Items(side(dir).sid).u8(ESPIQ_KEY_GAIN_MODE, automatic), 0, "gain mode");
    }
    bool getGainMode(const int dir, const size_t) const override
    {
        return cached([&] { return side(dir).gain_mode; });
    }
    void setGain(const int dir, const size_t, const std::string &, const double db) override
    {
        const SoapySDR::Range r = gain_range(dir);
        const int32_t v = static_cast<int32_t>(std::lround(std::min(std::max(db, r.minimum()), r.maximum()) * 100));
        const uint16_t key = dir == SOAPY_SDR_TX ? ESPIQ_KEY_DIG_GAIN : ESPIQ_KEY_GAIN;
        set(Items(side(dir).sid).i32(key, v), 0, "gain");
    }
    /* One element per direction. SoapySDR's own overall gain starts at 0 dB and never goes below: wrong for transmit.
     * */
    void setGain(const int dir, const size_t ch, const double db) override { setGain(dir, ch, "", db); }
    double getGain(const int dir, const size_t ch) const override { return getGain(dir, ch, ""); }
    SoapySDR::Range getGainRange(const int dir, const size_t) const override { return gain_range(dir); }
    double getGain(const int dir, const size_t, const std::string &) const override
    {
        return cached([&] { return side(dir).gain_cdb / 100.0; });
    }
    SoapySDR::Range getGainRange(const int dir, const size_t, const std::string &) const override
    {
        return gain_range(dir);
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
        set(Items(side(dir).sid).u64(ESPIQ_KEY_FREQ, static_cast<uint64_t>(std::llround(hz))), 0,
            "frequency", true);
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
    bool hasFrequencyCorrection(const int, const size_t) const override { return correctable_; }
    void setFrequencyCorrection(const int, const size_t, const double ppm) override
    {
        if (!correctable_) throw std::runtime_error("ESPIQ: the device has no frequency correction");
        const int32_t ppb = static_cast<int32_t>(std::lround(-1000 * ppm));
        set(Items(ESPIQ_SCOPE_DEVICE).i32(ESPIQ_KEY_FREQ_CORR, ppb), 0, "frequency correction", true);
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
        /* Of profiles with the same rate: the one with the format asked for (device argument format=ci16 or ci8), else
         * the proven one. */
        const auto nearer = [rate, this](const Profile &a, const Profile &b) {
            const double da = std::fabs(a.rate - rate), db = std::fabs(b.rate - rate);
            if (da != db) return da < db;
            const bool fa = (a.formats & wanted_) != 0, fb = (b.formats & wanted_) != 0;
            return fa != fb ? fa : a.experimental < b.experimental;
        };
        Side &d = side(dir);
        if (!d.exists) throw std::runtime_error("ESPIQ: the device cannot transmit");
        const Profile &p = *std::min_element(d.profiles.begin(), d.profiles.end(), nearer);
        if (std::fabs(p.rate - rate) > 1)
            SoapySDR::logf(SOAPY_SDR_WARNING, "ESPIQ: no profile with %.0f Sa/s, using %.0f", rate, p.rate);
        select_profile(d, p, ESPIQ_SET_ALLOW_RESTART);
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
        return reinterpret_cast<const Side *>(stream) == &side_[SOAPY_SDR_TX] ? TX_MTU : MTU;
    }

    SoapySDR::Stream *setupStream(const int dir, const std::string &format, const std::vector<size_t> &channels,
                                  const SoapySDR::Kwargs &) override
    {
        Side &d = side(dir);
        if (!d.exists) throw std::runtime_error("ESPIQ: the device cannot transmit");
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
            const int r = espiq_rx_start(dev_, d->sid, n, [](void *c, uint64_t i, const void *s, uint32_t k) {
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
        const Side &rx = side_[SOAPY_SDR_RX];
        size_t done = 0;
        flags = SOAPY_SDR_HAS_TIME;
        time_ns = SoapySDR::ticksToTimeNs(static_cast<long long>(queue_.front().index + queue_.front().used),
                                          queue_.front().rate);
        while (done < want && !queue_.empty() && !queue_.front().gap) {
            Block &b = queue_.front();
            const size_t n = std::min(want - done, b.iq.size() / 2 - b.used);
            const int16_t *in = b.iq.data() + 2 * b.used;
            if (rx.as_float) {
                float *out = static_cast<float *>(buffs[0]) + 2 * done;
                for (size_t k = 0; k < 2 * n; k++) out[k] = static_cast<float>(in[k] / rx.full_scale);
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

    int writeStream(SoapySDR::Stream *stream, const void *const *buffs, const size_t count, int &flags, const long long,
                    const long timeout_us) override
    {
        const Side &d = *reinterpret_cast<Side *>(stream);
        if (&d != &side_[SOAPY_SDR_TX] || active_ != &d) return SOAPY_SDR_STREAM_ERROR;
        if (flags & SOAPY_SDR_HAS_TIME) return SOAPY_SDR_NOT_SUPPORTED;
        if (failed_ || !running_) return SOAPY_SDR_STREAM_ERROR;
        const auto end = std::chrono::steady_clock::now() + std::chrono::microseconds(timeout_us);
        const size_t n = std::min(count, TX_MTU);
        uint8_t raw[4 * TX_MTU];
        size_t done = 0, converted = 0;             /* bytes per sample in raw: a new rate can change them */
        for (;;) {
            Lock lock(*this);
            const espiq_tx_status_t *s = espiq_tx_status(dev_);
            const size_t bytes = s->format == ESPIQ_FMT_CI8 ? 2 : 4;
            if (bytes != converted) to_device(d, buffs[0], n, converted = bytes, raw);
            const long k = espiq_tx_write(dev_, raw + done * bytes, static_cast<uint32_t>(n - done), 2);
            if (k < 0) return SOAPY_SDR_STREAM_ERROR;
            done += static_cast<size_t>(k);
            if (done == n && (flags & SOAPY_SDR_END_BURST) && n == count) finish_prebuffer(bytes);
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

    SoapySDR::Range gain_range(int dir) const
    {
        const Side &d = side(dir);
        if (dir == SOAPY_SDR_TX) return SoapySDR::Range(TX_LOWEST_DB, 0);
        if (d.gains.empty()) return SoapySDR::Range(0, 0);
        const double f = cached([&] { return static_cast<double>(d.freq); });
        for (size_t b = 0; b < d.bands.size(); b++) {
            const auto g = d.gains.find(static_cast<uint8_t>(b));
            if (f >= d.bands[b].min && f <= d.bands[b].max && g != d.gains.end())
                return SoapySDR::Range(g->second.min, g->second.max, g->second.step);
        }
        const auto all = d.gains.find(ESPIQ_BAND_ALL);
        const Gain &g = all != d.gains.end() ? all->second : d.gains.begin()->second;
        return SoapySDR::Range(g.min, g.max, g.step);
    }

    void read_caps()
    {
        std::vector<uint8_t> buf(65536);
        size_t n;
        int32_t level[2][2] = {{32768, 128}, {32768, 128}};   /* full scale by direction and format */
        std::map<uint8_t, int> dir_of;
        if (espiq_get_caps(dev_, buf.data(), buf.size(), &n)) throw std::runtime_error("ESPIQ: no capabilities");
        espiq_ir_t r;
        espiq_item_t it;
        espiq_ir_init(&r, buf.data(), n);
        while (espiq_ir_next(&r, &it)) {
            const uint8_t *v = it.value;
            if (it.key == ESPIQ_CAP_STREAM && it.len >= 1) {      /* the first item of every stream */
                const int dir = v[0] ? SOAPY_SDR_TX : SOAPY_SDR_RX;
                if (side_[dir].exists) continue;                  /* one channel per direction */
                side_[dir].exists = true;
                side_[dir].sid = it.scope;
                dir_of[it.scope] = dir;
            }
            const auto known = dir_of.find(it.scope);
            if (known == dir_of.end()) continue;
            Side &d = side_[known->second];
            if (it.key == ESPIQ_CAP_FREQ_RANGE && it.len >= 29)
                d.bands.push_back({static_cast<double>(espiq_get_u64(v)), static_cast<double>(espiq_get_u64(v + 8)),
                                  static_cast<double>(espiq_get_u64(v + 16))});
            if (it.key == ESPIQ_CAP_PROFILE && it.len >= 44 && (espiq_get_u16(v + 16) & ESPIQ_PF_CONTINUOUS))
                d.profiles.push_back({espiq_get_u16(v),
                                      static_cast<double>(espiq_get_u32(v + 2)) / espiq_get_u32(v + 6),
                                     static_cast<double>(espiq_get_u32(v + 10)), v[18],
                                     (espiq_get_u16(v + 16) & ESPIQ_PF_EXPERIMENTAL) != 0,
                                     text(v + 44, it.len - 44u)});
            if (it.key == ESPIQ_CAP_GAIN && it.len >= 18)
                d.gains[v[0]] = {static_cast<int32_t>(espiq_get_u32(v + 1)) / 100.0,
                                static_cast<int32_t>(espiq_get_u32(v + 5)) / 100.0,
                                static_cast<int32_t>(espiq_get_u32(v + 9)) / 100.0,
                                static_cast<int32_t>(espiq_get_u32(v + 13)) / 100.0};
            if (it.key == ESPIQ_CAP_AGC && it.len >= 1) d.agc = v[0] & 1;
            if (it.key == ESPIQ_CAP_LEVEL && it.len >= 6 && v[1] < 2)
                level[known->second][v[1]] = static_cast<int32_t>(espiq_get_u32(v + 2));
        }
        for (int dir = 0; dir < 2; dir++) {
            Side &d = side_[dir];
            d.exists = d.exists && !d.bands.empty() && !d.profiles.empty();
            d.full_scale = level[dir][ESPIQ_FMT_CI16];
            d.ci8_scale = static_cast<int>(std::lround(d.full_scale / level[dir][ESPIQ_FMT_CI8]));
        }
        if (!side_[SOAPY_SDR_RX].exists) throw std::runtime_error("ESPIQ: no continuous receive profile");
    }

    /* The device keeps the correction of an earlier program. */
    void read_correction()
    {
        uint8_t info[1024], out[16];
        const uint8_t ask[3] = {ESPIQ_KEY_FREQ_CORR & 0xff, ESPIQ_KEY_FREQ_CORR >> 8, ESPIQ_SCOPE_DEVICE};
        size_t n = 0;
        uint16_t st = 0;
        espiq_ir_t r;
        espiq_item_t it;
        if (espiq_get_info(dev_, info, sizeof info, &n)) return;
        espiq_ir_init(&r, info, n);
        while (espiq_ir_next(&r, &it))
            if (it.key == ESPIQ_INFO_FLAGS && it.len >= 4)
                correctable_ = (espiq_get_u32(it.value) & ESPIQ_DF_FREQ_CORR) != 0;
        if (!correctable_ || espiq_command(dev_, ESPIQ_OP_GET, ask, sizeof ask, out, sizeof out, &n, &st) || st) return;
        espiq_ir_init(&r, out, n);
        if (espiq_ir_next(&r, &it) && it.len >= 4) corr_ppb_ = static_cast<int32_t>(espiq_get_u32(it.value));
    }

    /* The richest format the profile has; the queue is 16 bit either way. */
    void select_profile(Side &d, const Profile &p, uint8_t flags)
    {
        const uint8_t usable = p.formats & wanted_ ? p.formats & wanted_ : p.formats;
        const uint8_t format = usable & (1u << ESPIQ_FMT_CI16) ? ESPIQ_FMT_CI16 : ESPIQ_FMT_CI8;
        const Items items = Items(d.sid).u16(ESPIQ_KEY_PROFILE, p.id).u8(ESPIQ_KEY_FORMAT, format);
        Lock lock(*this);
        const bool sending = &d == &side_[SOAPY_SDR_TX] && active_ == &d && espiq_tx_active(dev_);
        if (sending) {       /* its reserve has to fit the new rate; the other threads wait for dev_mutex_ meanwhile */
            uint16_t st;
            espiq_tx_stop(dev_, d.sid, &st);
            espiq_tx_poll(dev_, END_MS);
        }
        apply(items, flags, p.name.c_str());
        if (sending && !begin_tx()) throw std::runtime_error("ESPIQ: the transmit stream did not start again");
    }

    /* SET with the effective values kept. A setting that needs a restart gets one: the application asked for it. */
    void set(const Items &items, uint8_t flags, const char *what, bool retune = false)
    {
        Lock lock(*this);
        apply(items, flags, what, retune);
    }

    /* dev_mutex_ held */
    void apply(const Items &items, uint8_t flags, const char *what, bool retune = false)
    {
        uint8_t out[1024];
        size_t n = 0;
        uint16_t st = 0;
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
            if (it.scope == ESPIQ_SCOPE_DEVICE && it.key == ESPIQ_KEY_FREQ_CORR && it.len >= 4)
                corr_ppb_ = static_cast<int32_t>(espiq_get_u32(it.value));
            Side *const to = side_with(it.scope);
            if (!to) continue;
            Side &d = *to;
            if (it.key == ESPIQ_KEY_FREQ && it.len >= 8) d.freq = espiq_get_u64(it.value);
            if (it.key == ESPIQ_KEY_GAIN && it.len >= 4) d.gain_cdb = static_cast<int32_t>(espiq_get_u32(it.value));
            if (it.key == ESPIQ_KEY_DIG_GAIN && it.len >= 4) d.gain_cdb = static_cast<int32_t>(espiq_get_u32(it.value));
            if (it.key == ESPIQ_KEY_GAIN_MODE && it.len >= 1) d.gain_mode = it.value[0] != 0;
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

    /* ---------- transmit ---------- */

    /* The application's samples as device samples. */
    static void to_device(const Side &d, const void *in, size_t n, size_t bytes, uint8_t *raw)
    {
        const double scale = bytes == 2 ? d.full_scale / d.ci8_scale : d.full_scale;
        const long lo = bytes == 2 ? -128 : -32768, hi = bytes == 2 ? 127 : 32767;
        for (size_t k = 0; k < 2 * n; k++) {
            long v;
            if (d.as_float) v = std::lround(static_cast<const float *>(in)[k] * scale);
            else if (bytes == 2)
                v = std::lround(static_cast<double>(static_cast<const int16_t *>(in)[k]) / d.ci8_scale);
            else v = static_cast<const int16_t *>(in)[k];
            v = std::min(std::max(v, lo), hi);
            if (bytes == 2) raw[k] = static_cast<uint8_t>(static_cast<int8_t>(v));
            else espiq_put_u16(raw + 2 * k, static_cast<uint16_t>(v));
        }
    }

    /* A burst that is shorter than the device's prebuffer would never start: zeros behind it. dev_mutex_ held. */
    void finish_prebuffer(size_t bytes)
    {
        const espiq_tx_status_t *s = espiq_tx_status(dev_);
        static const uint8_t zeros[1024] = {};
        while (s->state == ESPIQ_STATE_PREBUF && s->sent < prebuf_)
            if (espiq_tx_write(dev_, zeros, static_cast<uint32_t>(sizeof zeros / bytes), 100) <= 0) return;
    }

    /* dev_mutex_ held */
    bool begin_tx()
    {
        uint16_t st = 0;
        espiq_tx_start_t start = {};
        start.fill = start.prebuf = prebuf_ = static_cast<uint32_t>(
            profile(side_[SOAPY_SDR_TX]).rate * (espiq_baud(dev_) ? TX_SECONDS_UART : TX_SECONDS));
        const int r = espiq_tx_start(dev_, side_[SOAPY_SDR_TX].sid, &start, &st);
        if (r || st) SoapySDR::logf(SOAPY_SDR_ERROR, "ESPIQ: start failed: %d, %s", r, espiq_status_name(st));
        return !r && !st;
    }

    int start_tx()
    {
        Lock lock(*this);
        failed_ = false;
        underrun_ = false;
        if (!begin_tx()) return SOAPY_SDR_STREAM_ERROR;
        running_ = true;
        reader_ = std::thread([this] { report_loop(); });
        return 0;
    }

    void report_loop()
    {
        uint64_t seen = 0;
        uint32_t epoch = 0;
        while (running_) {
            while (waiting_ && running_) std::this_thread::sleep_for(std::chrono::microseconds(50));
            {
                std::lock_guard<std::mutex> l(dev_mutex_);
                const int r = espiq_tx_poll(dev_, 0);
                const espiq_tx_status_t *s = espiq_tx_status(dev_);
                std::lock_guard<std::mutex> q(queue_mutex_);
                if (s->epoch != epoch) { epoch = s->epoch; seen = 0; }
                if (s->underrun > seen) {
                    seen = s->underrun;
                    underrun_ = true;
                }
                if (r || !espiq_tx_active(dev_)) {
                    if (running_) SoapySDR::log(SOAPY_SDR_ERROR, "ESPIQ: the transmit stream was lost");
                    failed_ = true;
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
            finish_prebuffer(s->format == ESPIQ_FMT_CI8 ? 2 : 4);
            if (s->play >= s->sent || std::chrono::steady_clock::now() > end) break;
            espiq_tx_poll(dev_, 2);
        }
        uint16_t st;
        Lock lock(*this);
        espiq_tx_stop(dev_, side_[SOAPY_SDR_TX].sid, &st);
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
        if (active_ == &side_[SOAPY_SDR_TX]) { stop_tx(); active_ = nullptr; return; }
        active_ = nullptr;
        uint16_t st;
        Lock lock(*this);
        if (!espiq_rx_active(dev_)) return;
        espiq_rx_stop(dev_, side_[SOAPY_SDR_RX].sid, &st);
        espiq_rx_poll(dev_, END_MS);           /* the queued samples and the final report */
    }

    espiq_dev_t *dev_ = nullptr;
    mutable std::mutex dev_mutex_;
    mutable std::atomic<int> waiting_{0};
    SoapySDR::Kwargs info_;
    unsigned wanted_ = 0;                      /* format bits asked for; 0: any */
    Side side_[2];                             /* by SoapySDR direction */
    bool correctable_ = false;
    int32_t corr_ppb_ = 0;                    /* needs settings_mutex_ */
    mutable std::mutex settings_mutex_;
    std::atomic<Side *> active_{nullptr};      /* whose stream runs */

    std::thread reader_;
    std::atomic<bool> running_{false}, failed_{false};
    bool underrun_ = false;                    /* queue_mutex_ */
    uint32_t prebuf_ = 0;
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
