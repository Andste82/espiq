/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Tuning while a stream runs, through SoapySDR: the frequency correction, the AGC, and that a retune does not
 * change the gain. Needs an unmodulated carrier at minimum level that lasts 40 s, for example from a HackRF:
 *   hackrf_transfer -c 40 -f 2441300000 -s 2300000 -x 0 -a 0 -n 92000000
 *   SOAPY_SDR_PLUGIN_PATH=build/hostside/soapy build/hostside/soapy_tune PORT 2441300000 [gain dB]
 * The carrier should arrive with -40 to -15 dBFS: 20 dB below that the spurs of the receiver are stronger. A crystal
 * drifts by some 0.1 ppm during the test.
 */
#include <SoapySDR/Device.hpp>
#include <SoapySDR/Formats.hpp>

#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <vector>

static int failures;
static SoapySDR::Device *dev;
static SoapySDR::Stream *stream;
static double rate;
static size_t mean_of = 1;                   /* a fast profile: so many samples become one, rate is the one behind it */

struct Line { double hz, db; };              /* the strongest one, against the LO */

static Line measure()
{
    static const size_t N = 2048;
    std::vector<std::complex<float>> x(N), raw(N * mean_of), junk(4096);
    int flags;
    long long t;
    void *p[] = {junk.data()};
    /* what was still on its way, 0.7 s; then N samples in a row */
    for (double left = 0.7 * rate * double(mean_of); left > 0;) {
        const int n = dev->readStream(stream, p, junk.size(), flags, t, 1000000);
        if (n < 0 && n != SOAPY_SDR_OVERFLOW) { std::printf("FAIL  no samples: %d\n", n); std::exit(1); }
        left -= n > 0 ? n : 0;
    }
    for (size_t have = 0; have < raw.size();) {
        p[0] = raw.data() + have;
        const int n = dev->readStream(stream, p, raw.size() - have, flags, t, 1000000);
        have = n > 0 ? have + static_cast<size_t>(n) : 0;
    }
    for (size_t i = 0; i < N; i++) {
        std::complex<double> sum = 0;
        for (size_t k = 0; k < mean_of; k++) sum += std::complex<double>(raw[i * mean_of + k]);
        x[i] = std::complex<float>(sum / double(mean_of));
    }
    std::complex<double> mean = 0;
    for (const auto &v : x) mean += std::complex<double>(v) / double(N);
    double best = 0;
    int at = 0;
    for (int k = -int(N) / 2; k < int(N) / 2; k++) {
        const std::complex<double> turn = std::polar(1.0, -2 * M_PI * k / N);
        std::complex<double> sum = 0, w = 1;
        for (size_t i = 0; i < N; i++, w *= turn)
            sum += (std::complex<double>(x[i]) - mean) * w * (1 - std::cos(2 * M_PI * double(i) / N));
        if (std::norm(sum) > best) { best = std::norm(sum); at = k; }
    }
    return {at * rate / N, 10 * std::log10(best / double(N) / double(N))};
}

static void check(bool ok, const char *what, double a, double b)
{
    std::printf("%s", ok ? "ok    " : "FAIL  ");
    std::printf(what, a, b);
    std::printf("\n");
    std::fflush(stdout);
    failures += !ok;
}

int main(int argc, char **argv)
{
    if (argc < 3) { std::fprintf(stderr, "usage: soapy_tune PORT CARRIER_HZ [GAIN]\n"); return 2; }
    const double carrier = std::atof(argv[2]);
    dev = SoapySDR::Device::make(SoapySDR::Kwargs{{"driver", "espiq"}, {"port", argv[1]}});
    for (const double r : dev->listSampleRates(SOAPY_SDR_RX, 0))
        if (r < 160e3 && r > rate) rate = r;
    if (rate == 0) rate = dev->listSampleRates(SOAPY_SDR_RX, 0).front();
    dev->setSampleRate(SOAPY_SDR_RX, 0, rate);
    rate = dev->getSampleRate(SOAPY_SDR_RX, 0);
    if (rate > 160e3) mean_of = static_cast<size_t>(std::ceil(rate / 160e3));
    rate /= double(mean_of);
    const double gain = argc > 3 ? std::atof(argv[3]) : 50;
    dev->setGain(SOAPY_SDR_RX, 0, gain);
    if (!dev->hasFrequencyCorrection(SOAPY_SDR_RX, 0)) { std::printf("FAIL  no correction\n"); return 1; }
    dev->setFrequencyCorrection(SOAPY_SDR_RX, 0, 0);
    stream = dev->setupStream(SOAPY_SDR_RX, SOAPY_SDR_CF32);
    dev->activateStream(stream);

    const auto error = [&](const Line &l) { return l.hz - (carrier - dev->getFrequency(SOAPY_SDR_RX, 0)); };
    Line first = {0, -200};
    double off = 0;
    for (const double shift : {-0.6 * rate, -10e3, 0.6 * rate}) {     /* the crystal may be 20 ppm off */
        dev->setFrequency(SOAPY_SDR_RX, 0, carrier + shift);
        const Line l = measure();
        if (l.db > first.db) { first = l; off = error(l); }
    }
    const double ppm = -off / carrier * 1e6;
    check(std::fabs(ppm) < 40, "crystal %+.2f ppm, carrier %.1f dBFS", ppm, first.db);
    dev->setFrequencyCorrection(SOAPY_SDR_RX, 0, ppm);
    check(std::fabs(dev->getFrequencyCorrection(SOAPY_SDR_RX, 0) - ppm) < 0.001, "correction read back %+.3f ppm",
          dev->getFrequencyCorrection(SOAPY_SDR_RX, 0), 0);

    double level[2] = {0, 0};
    for (int g = 0; g < 2; g++) {
        dev->setFrequency(SOAPY_SDR_RX, 0, carrier - 10e3);
        dev->setGain(SOAPY_SDR_RX, 0, gain - 10 * g);                /* from here on only the frequency changes */
        level[g] = measure().db;
        double most = 0, wrong = 0;
        for (const double shift : {17e3, -14e3, 9e3, -10e3}) {
            dev->setFrequency(SOAPY_SDR_RX, 0, carrier + (shift > 0 ? 8e6 : -8e6));     /* far away and back */
            dev->setFrequency(SOAPY_SDR_RX, 0, carrier + shift);
            const Line l = measure();
            most = std::fmax(most, std::fabs(l.db - level[g]));
            wrong = std::fmax(wrong, std::fabs(error(l)));
        }
        check(most < 3, "gain %.0f dB: level within %.1f dB over 8 retunes", dev->getGain(SOAPY_SDR_RX, 0), most);
        check(wrong < 0.4e-6 * carrier, "gain %.0f dB: frequency within %.0f Hz", dev->getGain(SOAPY_SDR_RX, 0), wrong);
    }
    check(std::fabs(level[0] - level[1] - 10) < 3, "10 dB less gain: %.1f dB less", level[0] - level[1], 0);
    if (dev->hasGainMode(SOAPY_SDR_RX, 0)) {
        dev->setGainMode(SOAPY_SDR_RX, 0, true);
        const Line l = measure();
        check(dev->getGainMode(SOAPY_SDR_RX, 0) && std::fabs(error(l)) < 0.4e-6 * carrier,
              "AGC on: carrier %.1f dBFS, %+.0f Hz off", l.db, error(l));
        dev->setGainMode(SOAPY_SDR_RX, 0, false);
        const double again = measure().db;
        check(!dev->getGainMode(SOAPY_SDR_RX, 0) && std::fabs(again - level[1]) < 3,
              "AGC off: carrier %.1f dBFS, before %.1f", again, level[1]);
    }
    dev->setFrequencyCorrection(SOAPY_SDR_RX, 0, ppm + 5);          /* the correction itself, live */
    const double moved = measure().hz + (dev->getFrequency(SOAPY_SDR_RX, 0) - carrier);
    check(std::fabs(moved / carrier * 1e6 - 5) < 0.3, "5 ppm more: %+.2f ppm", moved / carrier * 1e6, 0);
    dev->setFrequencyCorrection(SOAPY_SDR_RX, 0, 0);
    dev->deactivateStream(stream);
    dev->closeStream(stream);
    SoapySDR::Device::unmake(dev);
    std::printf("%d failures\n", failures);
    return failures != 0;
}
