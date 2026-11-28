// SPDX-License-Identifier: MIT
#include "iqfix.h"

#include <algorithm>
#include <cmath>

#if defined(__SSE2__)
#include <emmintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

void IqSums::add(const int16_t *iq, unsigned count)
{
    // exact: |I|, |Q| <= 2^15, so a slice's squares stay far inside 64 bits (and inside a double's 53)
    int64_t a = 0, b = 0, aa = 0, bb = 0, ab = 0;
    unsigned k = 0;
#if defined(__SSE2__)
    // four pairs at a time: each product alone in its 32-bit lane (the other half of the pair zeroed), at most 2^30;
    // the products summed as doubles, the plain sums in 32 bits (2^15 x 2^15 at most per lane before they are added up)
    const __m128i mi = _mm_set1_epi32(0x0000ffff), mq = _mm_set1_epi32(int(0xffff0000u));
    const __m128i one_i = _mm_set1_epi32(1), one_q = _mm_set1_epi32(0x00010000);
    __m128i li4 = _mm_setzero_si128(), lq4 = _mm_setzero_si128();
    __m128d s2[6] = {_mm_setzero_pd(), _mm_setzero_pd(), _mm_setzero_pd(), _mm_setzero_pd(), _mm_setzero_pd(), _mm_setzero_pd()};
    const unsigned whole = count & ~3u, chunk = 4u * 32768u;  // lane sums of I or Q stay inside 32 bits over a chunk
    for (unsigned at = 0; at < whole; at += chunk) {
        const unsigned end = at + chunk < whole ? at + chunk : whole;
        for (k = at; k < end; k += 4) {
            const __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i *>(iq + 2 * k));
            const __m128i xi = _mm_and_si128(x, mi), xq = _mm_and_si128(x, mq);
            const __m128i xs = _mm_shufflehi_epi16(_mm_shufflelo_epi16(x, _MM_SHUFFLE(2, 3, 0, 1)), _MM_SHUFFLE(2, 3, 0, 1));
            li4 = _mm_add_epi32(li4, _mm_madd_epi16(x, one_i));
            lq4 = _mm_add_epi32(lq4, _mm_madd_epi16(x, one_q));
            const __m128i p[3] = {_mm_madd_epi16(xi, xi), _mm_madd_epi16(xq, xq), _mm_madd_epi16(xi, xs)};
            for (int j = 0; j < 3; ++j) {
                s2[2 * j] = _mm_add_pd(s2[2 * j], _mm_cvtepi32_pd(p[j]));
                s2[2 * j + 1] = _mm_add_pd(s2[2 * j + 1], _mm_cvtepi32_pd(_mm_shuffle_epi32(p[j], _MM_SHUFFLE(1, 0, 3, 2))));
            }
        }
        alignas(16) int32_t li[4], lq[4];
        _mm_store_si128(reinterpret_cast<__m128i *>(li), li4);
        _mm_store_si128(reinterpret_cast<__m128i *>(lq), lq4);
        for (int j = 0; j < 4; ++j) {
            a += li[j];
            b += lq[j];
        }
        li4 = lq4 = _mm_setzero_si128();
    }
    alignas(16) double d[12];
    for (int j = 0; j < 6; ++j) _mm_store_pd(d + 2 * j, s2[j]);
    aa += int64_t(d[0] + d[1] + d[2] + d[3]);
    bb += int64_t(d[4] + d[5] + d[6] + d[7]);
    ab += int64_t(d[8] + d[9] + d[10] + d[11]);
    k = whole;
#elif defined(__aarch64__)
    // four pairs at a time, I and Q apart: the plain sums in 32-bit lanes (2^15 a pair, so a chunk of 2^15 loads
    // stays inside them), the products (2^30 at most) added pairwise into 64-bit lanes
    int64x2_t s2[3] = {vdupq_n_s64(0), vdupq_n_s64(0), vdupq_n_s64(0)};
    const unsigned whole = count & ~3u, chunk = 4u * 32768u;
    for (unsigned at = 0; at < whole; at += chunk) {
        const unsigned end = at + chunk < whole ? at + chunk : whole;
        int32x4_t li = vdupq_n_s32(0), lq = vdupq_n_s32(0);
        for (k = at; k < end; k += 4) {
            const int16x4x2_t x = vld2_s16(iq + 2 * k);
            li = vaddw_s16(li, x.val[0]);
            lq = vaddw_s16(lq, x.val[1]);
            s2[0] = vpadalq_s32(s2[0], vmull_s16(x.val[0], x.val[0]));
            s2[1] = vpadalq_s32(s2[1], vmull_s16(x.val[1], x.val[1]));
            s2[2] = vpadalq_s32(s2[2], vmull_s16(x.val[0], x.val[1]));
        }
        a += vaddlvq_s32(li);
        b += vaddlvq_s32(lq);
    }
    aa += vaddvq_s64(s2[0]);
    bb += vaddvq_s64(s2[1]);
    ab += vaddvq_s64(s2[2]);
    k = whole;
#endif
    for (; k < count; ++k) {
        const int32_t i = iq[2 * k], q = iq[2 * k + 1];
        a += i;
        b += q;
        aa += i * i;
        bb += q * q;
        ab += i * q;
    }
    n += count;
    si += a;
    sq += b;
    sii += aa;
    sqq += bb;
    siq += ab;
    if (count) {  // the same about this add's own means
        const double m = double(count), da = double(a), db = double(b);
        const double ci = double(aa) - da * da / m, cq = double(bb) - db * db / m, cx = double(ab) - da * db / m;
        cii += ci;
        cqq += cq;
        ciq += cx;
        cii_cii += ci * ci;
        cqq_cqq += cq * cq;
        ciq_ciq += cx * cx;
        cii_cqq += ci * cq;
        cii_ciq += ci * cx;
        cqq_ciq += cq * cx;
        ++parts;
    }
}

void IqSums::add(const IqSums &o)
{
    n += o.n;
    si += o.si;
    sq += o.sq;
    sii += o.sii;
    sqq += o.sqq;
    siq += o.siq;
    cii += o.cii;
    cqq += o.cqq;
    ciq += o.ciq;
    cii_cii += o.cii_cii;
    cqq_cqq += o.cqq_cqq;
    ciq_ciq += o.ciq_ciq;
    cii_cqq += o.cii_cqq;
    cii_ciq += o.cii_ciq;
    cqq_ciq += o.cqq_ciq;
    parts += o.parts;
    for (unsigned k = 0; k < kBins; ++k) spec[k] += o.spec[k];
    frames += o.frames;
}

void IqSums::add_spectrum(const float *power)
{
    for (unsigned k = 0; k < kBins; ++k) spec[k] += power[k];
    ++frames;
}

bool IqSums::signal() const
{
    float v[kBins];
    unsigned m = 0;
    for (unsigned k = 3; k <= kBins - 3; ++k) v[m++] = spec[k];  // DC (bin 0) and two bins either side left out
    float peak = 0;
    for (unsigned k = 0; k < m; ++k) peak = std::max(peak, v[k]);
    std::nth_element(v, v + m / 2, v + m);
    return frames && peak >= kSignalRatio * v[m / 2];
}

uint64_t iq_apply(const IqParams &p, int16_t *iq, unsigned count)
{
    // I' = I - dc_i; Q' = gain Q + gain cross I - gain (dc_q + cross dc_i)
    const float gc = p.gain * p.cross, off_i = -p.dc_i, off_q = -p.gain * (p.dc_q + p.cross * p.dc_i);
    uint64_t clipped = 0;
    unsigned k = 0;
#if defined(__SSE2__)
    const __m128 m1 = _mm_setr_ps(1.0f, p.gain, 1.0f, p.gain), m2 = _mm_setr_ps(0.0f, gc, 0.0f, gc);
    const __m128 c = _mm_setr_ps(off_i, off_q, off_i, off_q);
    const __m128i top = _mm_set1_epi16(32767), bottom = _mm_set1_epi16(-32768);
    for (; k + 4 <= count; k += 4) {  // four pairs: eight int16
        const __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i *>(iq + 2 * k));
        const __m128 v0 = _mm_cvtepi32_ps(_mm_srai_epi32(_mm_unpacklo_epi16(x, x), 16));  // I0 Q0 I1 Q1
        const __m128 v1 = _mm_cvtepi32_ps(_mm_srai_epi32(_mm_unpackhi_epi16(x, x), 16));  // I2 Q2 I3 Q3
        const __m128 i0 = _mm_shuffle_ps(v0, v0, _MM_SHUFFLE(2, 2, 0, 0)), i1 = _mm_shuffle_ps(v1, v1, _MM_SHUFFLE(2, 2, 0, 0));
        const __m128 y0 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(v0, m1), _mm_mul_ps(i0, m2)), c);
        const __m128 y1 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(v1, m1), _mm_mul_ps(i1, m2)), c);
        const __m128i y = _mm_packs_epi32(_mm_cvtps_epi32(y0), _mm_cvtps_epi32(y1));  // saturating
        // a component at the int16 range's end was clipped there (the radio's own reach 8192 at most)
        const int over = _mm_movemask_epi8(_mm_or_si128(_mm_cmpeq_epi16(y, top), _mm_cmpeq_epi16(y, bottom)));
        if (over) clipped += unsigned(__builtin_popcount(unsigned(over))) / 2;
        _mm_storeu_si128(reinterpret_cast<__m128i *>(iq + 2 * k), y);
    }
#elif defined(__aarch64__)
    const float m1v[4] = {1.0f, p.gain, 1.0f, p.gain}, m2v[4] = {0.0f, gc, 0.0f, gc}, cv[4] = {off_i, off_q, off_i, off_q};
    const float32x4_t m1 = vld1q_f32(m1v), m2 = vld1q_f32(m2v), c = vld1q_f32(cv);
    const int16x8_t top = vdupq_n_s16(32767), bottom = vdupq_n_s16(-32768);
    for (; k + 4 <= count; k += 4) {  // four pairs: eight int16
        const int16x8_t x = vld1q_s16(iq + 2 * k);
        const float32x4_t v0 = vcvtq_f32_s32(vmovl_s16(vget_low_s16(x)));   // I0 Q0 I1 Q1
        const float32x4_t v1 = vcvtq_f32_s32(vmovl_s16(vget_high_s16(x)));  // I2 Q2 I3 Q3
        const float32x4_t i0 = vtrn1q_f32(v0, v0), i1 = vtrn1q_f32(v1, v1);  // I0 I0 I1 I1
        const float32x4_t y0 = vaddq_f32(vaddq_f32(vmulq_f32(v0, m1), vmulq_f32(i0, m2)), c);
        const float32x4_t y1 = vaddq_f32(vaddq_f32(vmulq_f32(v1, m1), vmulq_f32(i1, m2)), c);
        // to the nearest, ties to even, then saturating: as the SSE2 form
        const int16x8_t y = vcombine_s16(vqmovn_s32(vcvtnq_s32_f32(y0)), vqmovn_s32(vcvtnq_s32_f32(y1)));
        const uint16x8_t over = vorrq_u16(vceqq_s16(y, top), vceqq_s16(y, bottom));
        if (vmaxvq_u16(over)) clipped += vaddvq_u16(vshrq_n_u16(over, 15));
        vst1q_s16(iq + 2 * k, y);
    }
#endif
    for (; k < count; ++k) {
        const float i = iq[2 * k], q = iq[2 * k + 1];
        const float y[2] = {i + off_i, (q * p.gain + i * gc) + off_q};
        for (unsigned j = 0; j < 2; ++j) {
            float v = std::nearbyint(y[j]);
            if (v >= 32767.0f || v <= -32768.0f) {  // as the SSE2 form counts it
                ++clipped;
                v = v > 0 ? 32767.0f : -32768.0f;
            }
            iq[2 * k + j] = int16_t(v);
        }
    }
    return clipped;
}

bool IqEstimator::estimate(const IqSums &s, IqParams *out)
{
    if (s.n < 2) return false;
    const double n = double(s.n), mi = s.si / n, mq = s.sq / n;
    const double pii = s.sii / n - mi * mi, pqq = s.sqq / n - mq * mq, piq = s.siq / n - mi * mq;
    if (!(pii > 1e-3) || !(pqq > 1e-3)) return false;  // nothing but a constant
    const double cross = -piq / pii, rest = pqq - piq * piq / pii;
    if (!(rest > 0)) return false;
    const double gain = std::sqrt(pii / rest);
    if (!(gain >= kGainMin && gain <= kGainMax) || std::fabs(cross) > kCrossMax) return false;
    out->dc_i = float(mi);
    out->dc_q = float(mq);
    out->gain = float(gain);
    out->cross = float(cross);
    return true;
}

bool IqEstimator::measure(const IqSums &s, Measure *out)
{
    if (s.parts < 2 || !(s.cii > 1e-3) || !(s.cqq > 1e-3)) return false;
    const double A = s.cii, cross = -s.ciq / A, rest = s.cqq - s.ciq * s.ciq / A;
    if (!(rest > 0)) return false;
    const double g2 = A / rest, gain = std::sqrt(g2);
    if (!(gain >= kGainMin && gain <= kGainMax) || std::fabs(cross) > kCrossMax) return false;
    // A ratio of sums over the slots has, to first order, the error of the sum of its residuals:
    // for the cross term e = ciq + cross cii, for the squared gain e = cii - gain^2 (cqq + 2 cross ciq
    // + cross^2 cii), each a weighting w of a slot's (cii, cqq, ciq), whose squares sum to w' M w.
    auto spread = [&](double wi, double wq, double wx) {
        const double v = wi * wi * s.cii_cii + wq * wq * s.cqq_cqq + wx * wx * s.ciq_ciq +
                         2 * (wi * wq * s.cii_cqq + wi * wx * s.cii_ciq + wq * wx * s.cqq_ciq);
        return std::sqrt(std::max(v, 0.0) * double(s.parts) / double(s.parts - 1));
    };
    // The scatter of a handful of slots says little (four that carry the power agree by chance now and then), so the
    // error is never taken for less than what as many slots of white noise would leave: one over the root of the
    // samples in the slots that count, their number being the power's participation (sum^2 / sum of squares).
    const double counting = A * A / s.cii_cii, least = 1 / std::sqrt(counting * double(s.n) / double(s.parts));
    out->gain = gain;
    out->cross = cross;
    out->cross_error = std::max(spread(cross, 0, 1) / A, least);
    out->gain_error = std::max(gain * spread(1 - g2 * cross * cross, -g2, -2 * g2 * cross) / (2 * A), least);
    return true;
}

void IqEstimator::reset()
{
    std::lock_guard<std::mutex> lock(mutex_);
    acc_ = IqSums();
    params_ = IqParams();
    gain_ = 1;
    cross_ = gain_var_ = cross_var_ = 0;
    odd_ = 0;
    estimates_ = imbalance_estimates_ = restarts_ = 0;
}

IqParams IqEstimator::params() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return params_;
}

uint64_t IqEstimator::estimates() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return estimates_;
}

uint64_t IqEstimator::imbalance_estimates() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return imbalance_estimates_;
}

uint64_t IqEstimator::restarts() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return restarts_;
}

void IqEstimator::add(const IqSums &s)
{
    std::lock_guard<std::mutex> lock(mutex_);
    acc_.add(s);
    if (acc_.n < kSamples) return;
    IqParams e;
    Measure m;
    if (estimate(acc_, &e)) {
        const float w = estimates_ ? float(kWeight) : 1.0f;
        params_.dc_i += w * (e.dc_i - params_.dc_i);
        params_.dc_q += w * (e.dc_q - params_.dc_q);
        ++estimates_;
        // the imbalance only from a signal (IqSums::signal), by what the estimate's own errors allow
        if ((!acc_.frames || acc_.signal()) && measure(acc_, &m)) {
            const double rg = kErrorScale * m.gain_error, rc = kErrorScale * m.cross_error;
            const double gain_r = rg * rg + kErrorFloor * kErrorFloor, cross_r = rc * rc + kErrorFloor * kErrorFloor;
            auto start = [&] {
                gain_ = m.gain;
                cross_ = m.cross;
                gain_var_ = gain_r;
                cross_var_ = cross_r;
                odd_ = 0;
            };
            if (!imbalance_estimates_) {
                start();
                ++imbalance_estimates_;
            } else {
                gain_var_ += kDrift * kDrift;
                cross_var_ += kDrift * kDrift;
                const double dg = m.gain - gain_, dc = m.cross - cross_;
                const double sg = gain_var_ + gain_r, sc = cross_var_ + cross_r;
                if (dg * dg / sg + dc * dc / sc > kOdd) {
                    if (++odd_ >= 2) {  // twice in a row: the imbalance is another now
                        start();
                        ++restarts_;
                        ++imbalance_estimates_;
                    }
                } else {
                    odd_ = 0;
                    const double kg = gain_var_ / sg, kc = cross_var_ / sc;
                    gain_ += kg * dg;
                    cross_ += kc * dc;
                    gain_var_ *= 1 - kg;
                    cross_var_ *= 1 - kc;
                    ++imbalance_estimates_;
                }
            }
            params_.gain = float(gain_);
            params_.cross = float(cross_);
        }
    }
    acc_ = IqSums();
}
