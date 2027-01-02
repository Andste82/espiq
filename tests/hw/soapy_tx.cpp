/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Hardware test of the SoapySDR module's transmit direction, used the way applications use it:
 *     SOAPY_SDR_PLUGIN_PATH=build/hostside/soapy build/hostside/soapy_tx [seconds per rate] [MHz] [dB] [port]
 * THIS TRANSMITS a tone, by default at 2440 MHz and 0 dB. Short distance or a load.
 */
#include <SoapySDR/Device.hpp>
#include <SoapySDR/Errors.hpp>
#include <SoapySDR/Formats.hpp>

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>
#include <vector>

static int failures;

static void check(bool ok, const std::string &text)
{
    std::printf("%s  %s\n", ok ? "ok  " : "FAIL", text.c_str());
    std::fflush(stdout);
    if (!ok) failures++;
}

static double now()       /* RAW: CLOCK_MONOTONIC can run fast under WSL2 */
{
    timespec t;
    clock_gettime(CLOCK_MONOTONIC_RAW, &t);
    return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) * 1e-9;
}

/* Writes a tone at a seventh of the rate; returns the number of samples taken. */
static long send(SoapySDR::Device *d, SoapySDR::Stream *s, double rate, double seconds, int &underflows, int &errors)
{
    std::vector<std::complex<float>> block(d->getStreamMTU(s) / 7 * 7);
    for (size_t k = 0; k < block.size(); k++) block[k] = std::polar(1.0f, static_cast<float>(2 * M_PI * (k % 7) / 7));
    long done = 0;
    size_t at = 0;
    while (done < rate * seconds) {
        const void *const buffs[] = {block.data() + at};
        int flags = 0;
        const int n = d->writeStream(s, buffs, block.size() - at, flags, 0, 500000);
        if (n < 0) { errors++; if (n != SOAPY_SDR_TIMEOUT) break; continue; }
        done += n;
        at = (at + static_cast<size_t>(n)) % block.size();
        size_t mask = 0;
        long long t;
        if (d->readStreamStatus(s, mask, flags, t, 0) == SOAPY_SDR_UNDERFLOW) underflows++;
    }
    return done;
}

int main(int argc, char **argv)
try {
    const double seconds = argc > 1 ? std::atof(argv[1]) : 4, mhz = argc > 2 ? std::atof(argv[2]) : 2440;
    const double level = argc > 3 ? std::atof(argv[3]) : 0;
    SoapySDR::Device *d = SoapySDR::Device::make(
        "driver=espiq" + (argc > 4 ? ",port=" + std::string(argv[4]) : std::string()));
    check(d->getNumChannels(SOAPY_SDR_TX) == 1 && !d->getFullDuplex(SOAPY_SDR_TX, 0),
          "one transmit channel, half duplex");
    const auto rates = d->listSampleRates(SOAPY_SDR_TX, 0);
    bool all = true;
    /* USB can be slower towards the chip: ESP32-S3 §9.1 */
    for (const double rx : d->listSampleRates(SOAPY_SDR_RX, 0))
        all &= rx > *std::max_element(rates.begin(), rates.end()) || std::count(rates.begin(), rates.end(), rx) == 1;
    check(all && !rates.empty(), "every sample rate of receive up to the fastest one of transmit also there");
    d->setFrequency(SOAPY_SDR_TX, 0, mhz * 1e6);
    d->setGain(SOAPY_SDR_TX, 0, level);
    check(std::fabs(d->getGain(SOAPY_SDR_TX, 0) - level) < 0.02 && d->getFrequency(SOAPY_SDR_TX, 0) == mhz * 1e6,
          "settings read back: " + std::to_string(d->getFrequency(SOAPY_SDR_TX, 0)) + " Hz, " +
              std::to_string(d->getGain(SOAPY_SDR_TX, 0)) + " dB");
    if (failures) return 1;                                /* do not transmit at a level nobody asked for */
    bool refused = false;
    const double outside = d->getFrequencyRange(SOAPY_SDR_TX, 0).back().maximum() + 100e6;
    try { d->setFrequency(SOAPY_SDR_TX, 0, outside); } catch (const std::exception &) { refused = true; }
    check(refused, "a frequency outside the transmit bands refused");

    for (const double rate : rates) {
        d->setSampleRate(SOAPY_SDR_TX, 0, rate);
        SoapySDR::Stream *s = d->setupStream(SOAPY_SDR_TX, SOAPY_SDR_CF32);
        if (d->activateStream(s)) { check(false, "activate"); continue; }
        int underflows = 0, errors = 0;
        const double t0 = now();
        const long n = send(d, s, rate, seconds, underflows, errors);
        const double t = now() - t0, expected = n / rate;
        SoapySDR::Stream *other = d->setupStream(SOAPY_SDR_RX, SOAPY_SDR_CF32);
        const bool both = d->activateStream(other) == 0;
        d->closeStream(other);
        d->deactivateStream(s);
        const double drained = now() - t0;
        d->closeStream(s);
        check(!underflows && !errors && !both && t > expected - 0.35 && t < expected + 0.1 && drained > expected - 0.02,
              std::to_string(static_cast<long>(rate)) + " Sa/s: " + std::to_string(n) +
              " samples in " + std::to_string(t) + " s, all out after " + std::to_string(drained) + " s, underflows "
                  + std::to_string(underflows) +
              ", errors " + std::to_string(errors) + (both ? ", receive started too" : ""));
    }

    d->setSampleRate(SOAPY_SDR_TX, 0, rates[1]);
    SoapySDR::Stream *s = d->setupStream(SOAPY_SDR_TX, SOAPY_SDR_CF32);
    std::vector<std::complex<float>> burst(500, 0.5f);
    d->activateStream(s);
    const double t0 = now();
    size_t n = 0;
    while (n < burst.size()) {                 /* a call may take less: whole frames */
        const void *const buffs[] = {burst.data() + n};
        int flags = SOAPY_SDR_END_BURST;
        const int k = d->writeStream(s, buffs, burst.size() - n, flags, 0, 500000);
        if (k <= 0) break;
        n += static_cast<size_t>(k);
    }
    d->deactivateStream(s);
    check(n == burst.size() && now() - t0 < 1.5, "a burst shorter than the buffer goes out and ends");
    d->closeStream(s);

    const long some = static_cast<long>(std::min(200000.0, 2 * rates[1]));
    d->setFrequency(SOAPY_SDR_RX, 0, 2440e6);              /* and back to receive */
    SoapySDR::Stream *r = d->setupStream(SOAPY_SDR_RX, SOAPY_SDR_CF32);
    std::vector<std::complex<float>> in(1024);
    void *const rb[] = {in.data()};
    long got = 0, long_time = 0;                           /* reads without a sample */
    int flags = 0;
    long long t;
    d->activateStream(r);
    while (got < some && long_time < 3) {
        const int m = d->readStream(r, rb, in.size(), flags, t, 200000);
        if (m > 0) got += m;
        else long_time++;
    }
    check(got >= some && !long_time, "receive works after transmit: " + std::to_string(got) + " samples");
    d->deactivateStream(r);
    d->closeStream(r);
    SoapySDR::Device::unmake(d);
    std::printf("%d failures\n", failures);
    return failures != 0;
} catch (const std::exception &e) {
    std::printf("FAIL  %s\n", e.what());
    return 1;
}
