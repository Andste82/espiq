/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * SoapyESPIQ on hardware, used like an SDR application does. The transmit direction: soapy_tx.cpp.
 *   SOAPY_SDR_PLUGIN_PATH=build/hostside/soapy build/hostside/soapy_rx [seconds] [port] [number of rates] [MHz]
 * The number of rates is that of the device's continuous profiles (espiq caps): 10 on the ESP32-C5 and C6 (default),
 * fewer on a slow UART. A UART line can damage single frames: one overflow per
 * 20 s is allowed there.
 */
#include <SoapySDR/Device.hpp>
#include <SoapySDR/Errors.hpp>
#include <SoapySDR/Formats.hpp>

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
    std::printf("%s %s\n", ok ? "ok   " : "FAIL ", text.c_str());
    std::fflush(stdout);
    failures += !ok;
}
static double now()       /* RAW: CLOCK_MONOTONIC can run fast under WSL2 */
{
    timespec t;
    clock_gettime(CLOCK_MONOTONIC_RAW, &t);
    return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) * 1e-9;
}

struct Result {
    size_t samples = 0;
    int overflows = 0, timeouts = 0, errors = 0;
    double power = 0, seconds = 0;
};

static Result receive(SoapySDR::Device *d, SoapySDR::Stream *s, double seconds)
{
    Result r;
    std::vector<std::complex<float>> buf(1000);      /* on purpose no multiple of the frame size */
    void *b[] = {buf.data()};
    const double start = now();
    while (now() - start < seconds) {
        int flags = 0;
        long long t = 0;
        const int n = d->readStream(s, b, buf.size(), flags, t, 200000);
        if (n > 0) {
            r.samples += static_cast<size_t>(n);
            for (int k = 0; k < n; k++) r.power += std::norm(buf[static_cast<size_t>(k)]);
        } else if (n == SOAPY_SDR_OVERFLOW) r.overflows++;
        else if (n == SOAPY_SDR_TIMEOUT) r.timeouts++;
        else { r.errors++; break; }
    }
    r.seconds = now() - start;
    return r;
}

static bool uart;
static void judge(const char *name, const Result &r, double rate, double tolerance = 0.02)
{
    char t[200];
    const double got = static_cast<double>(r.samples) / r.seconds;
    const double level = 10 * std::log10(r.power / static_cast<double>(r.samples + 1) + 1e-12);
    std::snprintf(t, sizeof t, "%s: %.0f Sa/s of %.0f, overflows %d, timeouts %d, errors %d, level %.1f dBFS", name,
                  got, rate, r.overflows, r.timeouts, r.errors, level);
    check(std::fabs(got / rate - 1) < tolerance && r.overflows <= (uart ? 1 + static_cast<int>(r.seconds / 20) : 0) &&
              !r.timeouts && !r.errors, t);
}

int main(int argc, char **argv)
try {
    const double seconds = argc > 1 ? std::atof(argv[1]) : 5;
    const std::string which = "driver=espiq" + (argc > 2 ? ",port=" + std::string(argv[2]) : std::string());
    const size_t n_rates = argc > 3 ? static_cast<size_t>(std::atoi(argv[3])) : 10;
    const double base = argc > 4 ? std::atof(argv[4]) * 1e6 : 2440e6;
    const auto found = SoapySDR::Device::enumerate(which);
    check(found.size() == 1, "one device found: " + (found.empty() ? std::string("-") : found[0].at("label")));
    if (found.empty()) return 1;
    SoapySDR::Device *d = SoapySDR::Device::make(found[0]);
    check(SoapySDR::Device::enumerate(which).size() == 1, "still found while it is open");
    const auto rates = d->listSampleRates(SOAPY_SDR_RX, 0);
    check(rates.size() == n_rates, std::to_string(rates.size()) + " sample rates");
    uart = std::strtod(found[0].at("port").substr(found[0].at("port").rfind(':') + 1).c_str(), nullptr) >= 9600;
    const auto bands = d->getFrequencyRange(SOAPY_SDR_RX, 0);
    const auto gains = d->getGainRange(SOAPY_SDR_RX, 0);
    const double g_low = gains.maximum() < 76 ? gains.minimum() + 20 * gains.step() : 70;
    const double g_high = gains.maximum() < 76 ? gains.minimum() + 30 * gains.step() : 76;

    auto *s = d->setupStream(SOAPY_SDR_RX, SOAPY_SDR_CF32);
    d->setSampleRate(SOAPY_SDR_RX, 0, rates[0]);
    d->setFrequency(SOAPY_SDR_RX, 0, base);
    d->setGain(SOAPY_SDR_RX, 0, g_low);
    /* the device says what its PLL reaches: on the ESP32-S3 up to 458 Hz lower */
    check(std::fabs(d->getFrequency(SOAPY_SDR_RX, 0) - base) < 500 &&
          std::fabs(d->getGain(SOAPY_SDR_RX, 0) - g_low) < 0.01,
          "settings read back");
    check(d->activateStream(s) == 0, "activate");
    judge("first rate", receive(d, s, seconds), rates[0]);

    double longest = 0;
    for (int k = 0; k < 20; k++) {            /* like turning the tuning knob */
        const double t = now();
        d->setFrequency(SOAPY_SDR_RX, 0, base + 1e6 + k * 25e3);
        longest = std::max(longest, now() - t);
        receive(d, s, 0.03);
    }
    receive(d, s, 0.1);
    check(longest < 0.05, "20 retunes while running, longest call " + std::to_string(longest * 1e3) + " ms");
    d->setGain(SOAPY_SDR_RX, 0, g_high);
    judge("after retunes and gain", receive(d, s, seconds / 2), rates[0]);

    d->setSampleRate(SOAPY_SDR_RX, 0, rates[1]);
    receive(d, s, 0.3);
    judge("second rate, changed while running", receive(d, s, seconds), rates[1]);
    d->setSampleRate(SOAPY_SDR_RX, 0, rates.back());
    receive(d, s, 0.3);
    judge("highest rate", receive(d, s, seconds), rates.back());
    d->setSampleRate(SOAPY_SDR_RX, 0, rates[1]);
    receive(d, s, 0.3);
    bool refused = false;
    const double outside = bands[0].maximum() + 1000e6;
    try { d->setFrequency(SOAPY_SDR_RX, 0, outside); } catch (const std::exception &) { refused = true; }
    check(refused, "a frequency outside the bands refused");
    judge("still running after the refusal", receive(d, s, 1), rates[1], 0.05);

    d->setSampleRate(SOAPY_SDR_RX, 0, rates[0]);
    if (bands.size() > 1) {
        d->setFrequency(SOAPY_SDR_RX, 0, 5500e6);
        receive(d, s, 0.3);
        judge("band change while running", receive(d, s, 2), rates[0], 0.04);
    } else receive(d, s, 0.3);

    timespec pause{1, 600000000};
    nanosleep(&pause, nullptr);               /* an application that does not read: 1 s is kept, the rest dropped */
    const Result late = receive(d, s, 1);
    check(late.overflows == 1 && !late.errors, "one overflow after 1.6 s without reading");

    for (int k = 0; k < 5; k++) {
        d->deactivateStream(s);
        if (d->activateStream(s)) check(false, "activate again");
    }
    judge("after five restarts", receive(d, s, 2), rates[0], 0.04);
    d->deactivateStream(s);
    d->closeStream(s);
    SoapySDR::Device::unmake(d);
    std::printf("%d failures\n", failures);
    return failures != 0;
} catch (const std::exception &e) {
    std::printf("FAIL  %s\n", e.what());
    return 1;
}
