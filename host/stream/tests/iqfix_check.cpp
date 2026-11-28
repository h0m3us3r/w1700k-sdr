// SPDX-License-Identifier: MIT
// The DC and I/Q correction (src/iqfix.cpp) against the rule written out plainly: the sums of a slice exactly (the
// SSE2 form keeps its products apart and adds them as doubles), the correction to within one count of the arithmetic
// done in double (float rounding), the saturation count, the estimate of a known imbalance with its standard errors,
// and how the estimator folds estimates in: little of a poor one, a lone odd one left out, a lasting change at once.
// Prints the differences; exit 1 on any.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

#include "../src/iqfix.h"

int main()
{
    std::mt19937 rng(1);
    std::uniform_int_distribution<int> any(-32768, 32767), radio(-8192, 8191);
    unsigned differ = 0, cases = 0;

    // sums: odd lengths (the plain tail), the int16 range's ends, the radio's range
    for (int t = 0; t < 300; ++t, ++cases) {
        const unsigned n = 1 + rng() % 5000;
        std::vector<int16_t> v(2 * n);
        for (auto &x : v) x = int16_t(t % 3 == 0 ? (rng() & 1 ? 32767 : -32768) : t % 3 == 1 ? any(rng) : radio(rng));
        IqSums s;
        s.add(v.data(), n);
        int64_t a = 0, b = 0, aa = 0, bb = 0, ab = 0;
        for (unsigned k = 0; k < n; ++k) {
            const int64_t i = v[2 * k], q = v[2 * k + 1];
            a += i, b += q, aa += i * i, bb += q * q, ab += i * q;
        }
        if (a != s.si || b != s.sq || aa != s.sii || bb != s.sqq || ab != s.siq || int64_t(n) != s.n) {
            if (++differ < 5) std::printf("sums differ: case %d, %u pairs\n", t, n);
        }
        // the same about the add's own means, and their products
        const double m = n, ci = double(aa) - double(a) * double(a) / m, cq = double(bb) - double(b) * double(b) / m,
                     cx = double(ab) - double(a) * double(b) / m;
        auto off = [](double got, double want) { return std::fabs(got - want) > 1e-9 * (std::fabs(want) + 1); };
        if (s.parts != 1 || off(s.cii, ci) || off(s.cqq, cq) || off(s.ciq, cx) || off(s.cii_cii, ci * ci) || off(s.cqq_cqq, cq * cq) ||
            off(s.ciq_ciq, cx * cx) || off(s.cii_cqq, ci * cq) || off(s.cii_ciq, ci * cx) || off(s.cqq_ciq, cq * cx)) {
            if (++differ < 5) std::printf("sums about the mean differ: case %d, %u pairs\n", t, n);
        }
    }

    // the correction against double arithmetic; saturation counted where a component reaches the int16 range's end
    for (int t = 0; t < 300; ++t, ++cases) {
        const unsigned n = 1 + rng() % 3000;
        IqParams p;
        p.dc_i = float(radio(rng)) / 16; p.dc_q = float(radio(rng)) / 16;
        p.gain = 1 + float(int(rng() % 2001) - 1000) / 10000; p.cross = float(int(rng() % 2001) - 1000) / 20000;
        std::vector<int16_t> v(2 * n);
        for (auto &x : v) x = int16_t(t % 5 == 0 ? any(rng) : radio(rng));
        std::vector<int16_t> w = v;
        const uint64_t clipped = iq_apply(p, w.data(), n);
        uint64_t want_clipped = 0;
        unsigned off = 0;
        for (unsigned k = 0; k < n; ++k) {
            const double i = v[2 * k] - double(p.dc_i), q = v[2 * k + 1] - double(p.dc_q);
            const double y[2] = {i, double(p.gain) * (q + double(p.cross) * i)};
            for (int j = 0; j < 2; ++j) {
                double r = std::nearbyint(y[j]);
                if (r >= 32767 || r <= -32768) {
                    ++want_clipped;
                    r = r > 0 ? 32767 : -32768;
                }
                if (std::fabs(r - w[2 * k + j]) > 1) ++off;
            }
        }
        // a value within one count of the range's end may be counted on one side and not the other
        if (off || (clipped > want_clipped + n / 50 + 2) || (want_clipped > clipped + n / 50 + 2)) {
            if (++differ < 5) std::printf("correction differs: case %d, %u off by more than a count, clipped %llu want %llu\n", t,
                                          off, (unsigned long long)clipped, (unsigned long long)want_clipped);
        }
    }

    // the estimate of a known imbalance (a tone and some noise)
    {
        ++cases;
        const unsigned n = 1u << 20;
        std::normal_distribution<double> noise(0, 40);
        std::vector<int16_t> v(2 * n);
        const double g = 1.05, phi = 3.0 * M_PI / 180;
        for (unsigned k = 0; k < n; ++k) {
            const double th = 2 * M_PI * 0.0917 * k, re = 3000 * std::cos(th) + noise(rng), im = 3000 * std::sin(th) + noise(rng);
            v[2 * k] = int16_t(std::lrint(re + 150));
            v[2 * k + 1] = int16_t(std::lrint(g * (im * std::cos(phi) - re * std::sin(phi)) - 80));
        }
        IqSums s;
        s.add(v.data(), n);
        IqParams e;
        const bool ok = IqEstimator::estimate(s, &e);
        if (!ok || std::fabs(e.dc_i - 150) > 0.5 || std::fabs(e.dc_q + 80) > 0.5 || std::fabs(e.gain - 1 / (g * std::cos(phi))) > 1e-3 ||
            std::fabs(e.cross - g * std::sin(phi)) > 1e-3) {
            ++differ;
            std::printf("estimate: %d dc %.2f %.2f gain %.5f cross %.5f\n", ok, e.dc_i, e.dc_q, e.gain, e.cross);
        }
    }
    // An estimate's errors, and the estimator's folding. Streams of noise (a proper signal) through a known imbalance,
    // a slot (2048 pairs) at a time: `slots` of them, of which `loud` (spread evenly) carry noise of 3000 counts and
    // the rest of 30, as a band does in which a few frames carry the power.
    {
        const unsigned per = 2048, slots = unsigned(IqEstimator::kSamples / per);
        std::normal_distribution<double> unit(0, 1);
        auto block = [&](double g, double phi_deg, unsigned loud) {
            const double phi = phi_deg * M_PI / 180;
            IqSums sums;
            std::vector<int16_t> v(2 * per);
            for (unsigned slot = 0; slot < slots; ++slot) {
                const bool is_loud = loud >= slots || (loud && slot % (slots / loud) == slots / loud / 2);
                const double rms = is_loud ? 3000 : 30;
                for (unsigned k = 0; k < per; ++k) {
                    const double re = rms * unit(rng), im = rms * unit(rng);
                    v[2 * k] = int16_t(std::lrint(re + 150));
                    v[2 * k + 1] = int16_t(std::lrint(g * (im * std::cos(phi) - re * std::sin(phi)) - 80));
                }
                sums.add(v.data(), per);
            }
            return sums;
        };
        auto want = [](double g, double phi_deg, double *gain, double *cross) {
            const double phi = phi_deg * M_PI / 180;
            *gain = 1 / (g * std::cos(phi));
            *cross = g * std::sin(phi);
        };
        double gain_a, cross_a, gain_b, cross_b;
        want(1.05, 3.0, &gain_a, &cross_a);
        want(1.02, 2.0, &gain_b, &cross_b);
        auto far = [](const IqParams &p, double gain, double cross) { return std::hypot(double(p.gain) - gain, double(p.cross) - cross); };

        // every slot loud: the errors are small, and the estimate within a few of them of the truth
        {
            ++cases;
            IqEstimator::Measure m;
            const IqSums s = block(1.05, 3.0, slots);
            const bool ok = IqEstimator::measure(s, &m);
            if (!ok || !(m.gain_error > 2e-4 && m.gain_error < 3e-3) || !(m.cross_error > 2e-4 && m.cross_error < 3e-3) ||
                std::fabs(m.gain - gain_a) > 5 * m.gain_error || std::fabs(m.cross - cross_a) > 5 * m.cross_error) {
                ++differ;
                std::printf("measure: %d gain %.5f +- %.5f (%.5f) cross %.5f +- %.5f (%.5f)\n", ok, m.gain, m.gain_error, gain_a, m.cross,
                            m.cross_error, cross_a);
            }
        }
        // four slots loud: single estimates scatter by more than a hundredth and say so (an error of at least what
        // four slots of white noise leave, 1 / sqrt(4 x 2048)); the estimator, which takes of each what its errors
        // allow, stays within 8 thousandths of the truth from the 30th on (the mean of thirty
        // such estimates is good to about 3; six seeds gave 2 to 6)
        {
            ++cases;
            IqEstimator e;
            double worst_single = 0, worst_folded = 0, least_error = 1;
            for (int k = 0; k < 60; ++k) {
                const IqSums s = block(1.05, 3.0, 4);
                IqEstimator::Measure m;
                if (!IqEstimator::measure(s, &m)) continue;
                worst_single = std::max(worst_single, std::hypot(m.gain - gain_a, m.cross - cross_a));
                least_error = std::min(least_error, std::min(m.gain_error, m.cross_error));
                e.add(s);
                if (k >= 30) worst_folded = std::max(worst_folded, far(e.params(), gain_a, cross_a));
            }
            if (!(worst_single > 0.01) || !(least_error > 0.0105) || !(worst_folded < 8e-3) || e.restarts() != 0) {
                ++differ;
                std::printf("bursts: single estimates off by up to %.4f (least error %.4f), folded by up to %.4f, %llu restarts\n",
                            worst_single, least_error, worst_folded, static_cast<unsigned long long>(e.restarts()));
            }
        }
        // a steady signal; one estimate of another imbalance among them is left out; a lasting change is taken at the
        // second estimate that shows it
        {
            ++cases;
            IqEstimator e;
            bool ok = true;
            for (int k = 0; k < 6; ++k) e.add(block(1.05, 3.0, slots));
            ok = ok && far(e.params(), gain_a, cross_a) < 2e-3 && e.imbalance_estimates() == 6;
            e.add(block(1.02, 2.0, slots));  // odd: left out
            ok = ok && far(e.params(), gain_a, cross_a) < 2e-3 && e.imbalance_estimates() == 6 && e.estimates() == 7;
            for (int k = 0; k < 3; ++k) e.add(block(1.05, 3.0, slots));
            ok = ok && far(e.params(), gain_a, cross_a) < 2e-3 && e.restarts() == 0 && e.imbalance_estimates() == 9;
            e.add(block(1.02, 2.0, slots));
            ok = ok && far(e.params(), gain_a, cross_a) < 2e-3;
            e.add(block(1.02, 2.0, slots));  // twice in a row: believed (one estimate's worth: about a thousandth each)
            ok = ok && far(e.params(), gain_b, cross_b) < 4e-3 && e.restarts() == 1;
            // and the offsets, which every estimate moves (noise of 3000 counts: a mean good to about 3)
            const IqParams p = e.params();
            ok = ok && std::fabs(p.dc_i - 150) < 8 && std::fabs(p.dc_q + 80) < 8;
            if (!ok) {
                ++differ;
                const IqParams q = e.params();
                std::printf("folding: gain %.5f cross %.5f dc %.2f %.2f, %llu of %llu estimates, %llu restarts\n", q.gain, q.cross, q.dc_i,
                            q.dc_q, static_cast<unsigned long long>(e.imbalance_estimates()),
                            static_cast<unsigned long long>(e.estimates()), static_cast<unsigned long long>(e.restarts()));
            }
        }
    }
    // the signal test: a flat spectrum (noise) is not a signal, a line 10 dB over the median is, DC does not count
    {
        cases += 3;
        IqSums flat, line, dc;
        std::vector<float> p(IqSums::kBins);
        std::exponential_distribution<float> chi2(1.0f);   // one bin of complex noise
        for (int f = 0; f < 32; ++f) {
            for (auto &v : p) v = chi2(rng);
            flat.add_spectrum(p.data());
            p[100] += 15.0f; line.add_spectrum(p.data());
            p[100] -= 15.0f; p[0] += 1000.0f; p[1] += 500.0f; dc.add_spectrum(p.data());
        }
        if (flat.signal() || !line.signal() || dc.signal()) {
            ++differ;
            std::printf("signal test: flat %d line %d dc %d\n", flat.signal(), line.signal(), dc.signal());
        }
    }
    std::printf("iqfix: %u cases, %u differ\n", cases, differ);
    return differ ? 1 : 0;
}
