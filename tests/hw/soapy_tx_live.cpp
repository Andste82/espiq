/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * THIS TRANSMITS at a low level. Changes every setting while a transmit stream runs, through SoapySDR. Started by
 * tx_live.py, which listens. Prints one line per step: seconds since the start, name, frequency of the tone in Hz.
 *   soapy_tx_live PORT HZ LEVEL_DB [HIGHEST_RATE]
 */
#include <SoapySDR/Device.hpp>
#include <SoapySDR/Formats.hpp>

#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <vector>

int main(int argc, char **argv)
try {
    if (argc < 4) return 2;
    const double hz = std::atof(argv[2]), level = std::atof(argv[3]);
    SoapySDR::Device *d = SoapySDR::Device::make(SoapySDR::Kwargs{{"driver", "espiq"}, {"port", argv[1]}});
    std::vector<double> rates = d->listSampleRates(SOAPY_SDR_TX, 0);
    while (argc > 4 && rates.size() > 1 && rates.back() > std::atof(argv[4])) rates.pop_back();
    d->setFrequencyCorrection(SOAPY_SDR_TX, 0, 0);
    d->setSampleRate(SOAPY_SDR_TX, 0, rates[0]);
    d->setFrequency(SOAPY_SDR_TX, 0, hz);
    d->setGain(SOAPY_SDR_TX, 0, level);
    if (std::fabs(d->getGain(SOAPY_SDR_TX, 0) - level) > 0.02) return 1;
    SoapySDR::Stream *s = d->setupStream(SOAPY_SDR_TX, SOAPY_SDR_CF32);
    const int period = rates[0] > 2e6 ? 56 : 7;          /* near enough to the carrier for the HackRF */
    std::vector<std::complex<float>> block(d->getStreamMTU(s) / period * period);
    for (size_t k = 0; k < block.size(); k++)
        block[k] = std::polar(1.0f, static_cast<float>(2 * M_PI * (k % period) / period));
    if (d->activateStream(s)) return 1;
    const auto t0 = std::chrono::steady_clock::now();
    const auto seconds = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };

    const char *const names[] = {"start", "frequency", "correction", "rate", "level", "rate-back"};
    size_t at = 0;
    for (int step = 0; step < 6; step++) {
        if (step == 1) d->setFrequency(SOAPY_SDR_TX, 0, hz + 300e3);
        if (step == 2) d->setFrequencyCorrection(SOAPY_SDR_TX, 0, -20);      /* a slow crystal: the LO goes up */
        if (step == 3) d->setSampleRate(SOAPY_SDR_TX, 0, rates.back());
        if (step == 4) d->setGain(SOAPY_SDR_TX, 0, level - 10);
        if (step == 5) { d->setGain(SOAPY_SDR_TX, 0, level); d->setSampleRate(SOAPY_SDR_TX, 0, rates[0]); }
        const double lo = hz + (step >= 1 ? 300e3 : 0) + (step >= 2 ? 20e-6 * hz : 0);
        std::printf("%.3f %s %.0f\n", seconds(), names[step], lo + d->getSampleRate(SOAPY_SDR_TX, 0) / period);
        std::fflush(stdout);
        int bad = 0;
        for (const double end = seconds() + 1.8; seconds() < end && bad < 3;) {
            const void *const buffs[] = {block.data() + at};
            int flags = 0;
            const int n = d->writeStream(s, buffs, block.size() - at, flags, 0, 500000);
            if (n < 0) { bad++; continue; }
            at = (at + static_cast<size_t>(n)) % block.size();
        }
        if (bad >= 3) { std::printf("%.3f broken 0\n", seconds()); break; }
    }
    std::printf("%.3f end 0\n", seconds());
    d->deactivateStream(s);
    d->closeStream(s);
    d->setFrequencyCorrection(SOAPY_SDR_TX, 0, 0);
    SoapySDR::Device::unmake(d);
    return 0;
} catch (const std::exception &e) {
    std::printf("0 exception 0\n");
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
