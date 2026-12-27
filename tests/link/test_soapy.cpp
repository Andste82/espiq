/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * The SoapySDR driver against the simulated device: test_soapy SoapyESPIQ.so */
#include <unistd.h>

#include <SoapySDR/Device.hpp>
#include <SoapySDR/Errors.hpp>
#include <SoapySDR/Formats.h>
#include <SoapySDR/Logger.hpp>
#include <SoapySDR/Modules.hpp>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

extern "C" {
#include "fake_device.h"
#include "test.h"
}

static SoapySDR::Device *open_fake(const fake_t *f)
{
    return SoapySDR::Device::make("driver=espiq,port=" + std::string(fake_path(f)));
}

/* Reads until a call returns something else than a time-out; at most 4 s. */
static int read_some(SoapySDR::Device *d, SoapySDR::Stream *s, std::vector<int16_t> &buf, long long *t = nullptr)
{
    void *p[] = {buf.data()};
    int flags = 0, r = SOAPY_SDR_TIMEOUT;
    long long ns = 0;
    for (int k = 0; k < 40 && r == SOAPY_SDR_TIMEOUT; k++) r = d->readStream(s, p, buf.size() / 2, flags, ns, 100000);
    if (t) *t = ns;
    return r;
}

/* The chip restarts, its port stays: the next activation brings all settings back. */
static void test_restart(void)
{
    fake_config_t c = {};
    c.max_payload = 2048;
    fake_t *f = fake_start(&c);
    SoapySDR::Device *d = open_fake(f);
    std::vector<int16_t> buf(2 * 4096);
    d->setFrequency(SOAPY_SDR_RX, 0, 2410e6);
    d->setGain(SOAPY_SDR_RX, 0, 30);
    d->setGain(SOAPY_SDR_TX, 0, -7);
    SoapySDR::Stream *s = d->setupStream(SOAPY_SDR_RX, SOAPY_SDR_CS16);
    for (int with_set = 0; with_set < 2; with_set++) {
        CHECK_EQ(d->activateStream(s), 0);
        CHECK(read_some(d, s, buf) > 0);
        fake_reset(f);
        CHECK(fake_frequency(f, 0) != 2410000000u);
        int r = 1;
        for (int k = 0; k < 2000 && r > 0; k++) r = read_some(d, s, buf);
        CHECK_EQ(r, SOAPY_SDR_STREAM_ERROR);
        if (with_set) d->setGain(SOAPY_SDR_RX, 0, 31);
        d->deactivateStream(s);
        CHECK_EQ(d->activateStream(s), 0);
        CHECK(read_some(d, s, buf) > 0);
        CHECK_EQ(fake_frequency(f, 0), 2410000000u);
        CHECK_EQ(fake_gain(f, 0), with_set ? 3100 : 3000);
        CHECK_EQ(fake_gain(f, 1), -700);
        d->deactivateStream(s);
    }
    d->closeStream(s);
    SoapySDR::Device::unmake(d);
    fake_stop(f);
}

/* One time stamp per call: samples from before and after a jump never come together. The simulated samples count up. */
static void test_time(void)
{
    fake_config_t c = {};
    c.max_payload = 2048;
    fake_t *f = fake_start(&c);
    SoapySDR::Device *d = open_fake(f);
    SoapySDR::Stream *s = d->setupStream(SOAPY_SDR_RX, SOAPY_SDR_CS16);
    std::vector<int16_t> buf(2 * 5000);
    CHECK_EQ(d->activateStream(s), 0);
    const double rate = d->getSampleRate(SOAPY_SDR_RX, 0);
    int jumps = 0;
    long long next = -1;
    for (int k = 0; k < 60; k++) {
        if (k % 5 == 2) { d->setFrequency(SOAPY_SDR_RX, 0, 2410e6 + k * 1e6); fake_skip(f, 400); usleep(150000); }
        long long ns = 0;
        const int n = read_some(d, s, buf, &ns);
        CHECK(n > 0);
        if (n <= 0) break;
        const long long first = std::llround(static_cast<double>(ns) * 1e-9 * rate);
        CHECK_EQ(static_cast<uint16_t>(buf[0]), first & 0xffff);
        for (int i = 1; i < n; i++)
            if (static_cast<uint16_t>(buf[2 * i]) != ((first + i) & 0xffff)) { CHECK(!"jump inside a call"); break; }
        jumps += next >= 0 && first != next;
        next = first + n;
    }
    CHECK(jumps >= 5);
    d->closeStream(s);
    SoapySDR::Device::unmake(d);
    fake_stop(f);
}

/* Deactivating one direction leaves the other alone; the end of a burst is no underflow, a late block is one. */
static void test_transmit(void)
{
    fake_config_t c = {};
    c.max_payload = 2048;
    fake_t *f = fake_start(&c);
    SoapySDR::Device *d = open_fake(f);
    SoapySDR::Stream *rx = d->setupStream(SOAPY_SDR_RX, SOAPY_SDR_CS16);
    SoapySDR::Stream *tx = d->setupStream(SOAPY_SDR_TX, SOAPY_SDR_CS16);
    std::vector<int16_t> zeros(2 * 65536);
    const auto send = [&](size_t n, int flags) {
        while (n) {
            const void *p[] = {zeros.data()};
            int fl = flags;
            const int r = d->writeStream(tx, p, n, fl, 0, 1000000);
            CHECK(r > 0);
            if (r <= 0) return;
            n -= static_cast<size_t>(r);
        }
    };
    const auto status = [&](long us) {
        size_t mask = 0;
        int fl = 0;
        long long t = 0;
        return d->readStreamStatus(tx, mask, fl, t, us);
    };
    CHECK_EQ(d->activateStream(tx), 0);
    d->deactivateStream(rx);
    for (int k = 0; k < 3; k++) {
        send(30000, SOAPY_SDR_END_BURST);
        CHECK_EQ(status(900000), SOAPY_SDR_TIMEOUT);            /* 0.4 s of samples, then the pause */
    }
    send(30000, 0);
    CHECK_EQ(status(1500000), SOAPY_SDR_UNDERFLOW);
    d->deactivateStream(tx);
    d->closeStream(tx);
    d->closeStream(rx);
    SoapySDR::Device::unmake(d);
    fake_stop(f);
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    const std::string error = SoapySDR::loadModule(argv[1]);
    if (!error.empty()) { fprintf(stderr, "%s\n", error.c_str()); return 2; }
    SoapySDR::setLogLevel(SOAPY_SDR_CRITICAL);
    RUN(test_restart);
    RUN(test_time);
    RUN(test_transmit);
    return test_summary();
}
