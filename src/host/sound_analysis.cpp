#include "sound_analysis.h"

#include <miniz.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <complex>
#include <numeric>

namespace scc::host
{

namespace
{

constexpr double kPi = 3.14159265358979323846;
constexpr double kFloorDb = -140.0;
constexpr double kMinHz = 20.0, kMaxHz = 20000.0;
constexpr double kPictureRangeDb = 90.0;

double Db(double power) { return power > 0 ? 10.0 * std::log10(power) : kFloorDb; }
double AmpDb(double amp) { return amp > 0 ? 20.0 * std::log10(amp) : kFloorDb; }
double Round(double v, int digits)
{
    const double k = std::pow(10.0, digits);
    return std::round(v * k) / k;
}
double NoteHz(double note) { return 440.0 * std::pow(2.0, (note - 69.0) / 12.0); }
double HzToNote(double hz) { return 69.0 + 12.0 * std::log2(hz / 440.0); }

void Fft(std::vector<std::complex<double>>& a)
{
    const size_t n = a.size();
    for (size_t i = 1, j = 0; i < n; ++i)
    {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1)
    {
        const double ang = -2 * kPi / double(len);
        const std::complex<double> wl(std::cos(ang), std::sin(ang));
        for (size_t i = 0; i < n; i += len)
        {
            std::complex<double> w(1);
            for (size_t k = 0; k < len / 2; ++k)
            {
                const auto u = a[i + k], v = a[i + k + len / 2] * w;
                a[i + k] = u + v;
                a[i + k + len / 2] = u - v;
                w *= wl;
            }
        }
    }
}

/// Power spectrum (n/2 + 1 bins) of n samples of x from start (zero outside). A 4-term
/// Blackman-Harris window: its side lobes stay 92 dB down, so the floor between harmonics is the
/// sound's and not the window's. The scale makes a full-scale sine's peak bin about 0 dB.
std::vector<double> PowerSpectrum(const std::vector<float>& x, long long start, size_t n)
{
    std::vector<std::complex<double>> a(n);
    double wsum = 0;
    for (size_t i = 0; i < n; ++i)
    {
        const double t = 2 * kPi * double(i) / double(n - 1);
        const double w = 0.35875 - 0.48829 * std::cos(t) + 0.14128 * std::cos(2 * t) - 0.01168 * std::cos(3 * t);
        wsum += w;
        const long long j = start + (long long)i;
        a[i] = (j >= 0 && j < (long long)x.size()) ? x[size_t(j)] * w : 0.0;
    }
    Fft(a);
    std::vector<double> p(n / 2 + 1);
    const double scale = 2.0 / wsum;
    for (size_t i = 0; i < p.size(); ++i) p[i] = std::norm(a[i] * scale);
    return p;
}

/// Mean power spectrum over [from, to) samples, frames of n with 75 % overlap.
std::vector<double> MeanSpectrum(const std::vector<float>& x, size_t from, size_t to, size_t n)
{
    std::vector<double> sum(n / 2 + 1, 0.0);
    int frames = 0;
    if (to <= from + n)
    {
        // shorter than a frame: one frame centred on the stretch
        const long long c = (long long)(from + to) / 2;
        sum = PowerSpectrum(x, c - (long long)n / 2, n);
        return sum;
    }
    for (size_t s = from; s + n <= to; s += n / 4, ++frames)
    {
        const auto p = PowerSpectrum(x, (long long)s, n);
        for (size_t i = 0; i < p.size(); ++i) sum[i] += p[i];
    }
    for (auto& v : sum) v /= std::max(1, frames);
    return sum;
}

/// The strongest bin in [lo, hi] Hz, refined by a parabola through its neighbours (in dB).
bool PeakIn(const std::vector<double>& p, double binHz, double lo, double hi, double& hz, double& db)
{
    size_t a = size_t(std::max(1.0, std::floor(lo / binHz))), b = size_t(std::min(double(p.size() - 2), std::ceil(hi / binHz)));
    if (a > b) return false;
    size_t best = a;
    for (size_t i = a; i <= b; ++i)
        if (p[i] > p[best]) best = i;
    const double y0 = Db(p[best - 1]), y1 = Db(p[best]), y2 = Db(p[best + 1]);
    const double den = y0 - 2 * y1 + y2;
    const double d = std::fabs(den) > 1e-12 ? std::clamp(0.5 * (y0 - y2) / den, -0.5, 0.5) : 0.0;
    hz = (double(best) + d) * binHz;
    db = y1 - 0.25 * (y0 - y2) * d;
    return true;
}

nlohmann::json NoteJson(double hz)
{
    const double n = HzToNote(hz);
    const int nearest = int(std::lround(n));
    return {{"hz", Round(hz, 1)}, {"note", NoteName(nearest)}, {"cents", int(std::lround((n - nearest) * 100))}};
}

std::vector<float> Mono(const std::vector<float>& l, const std::vector<float>& r)
{
    std::vector<float> m(std::min(l.size(), r.size()));
    for (size_t i = 0; i < m.size(); ++i) m[i] = 0.5f * (l[i] + r[i]);
    return m;
}

/// Picks up to max points of a series, evenly spaced.
template <class T>
std::vector<T> Thin(const std::vector<T>& v, size_t max)
{
    if (v.size() <= max) return v;
    std::vector<T> out;
    for (size_t i = 0; i < max; ++i) out.push_back(v[i * (v.size() - 1) / (max - 1)]);
    return out;
}

// ---------------------------------------------------------------------------- pictures

struct Image
{
    int w, h;
    std::vector<uint8_t> rgb;
    Image(int w_, int h_, uint8_t r, uint8_t g, uint8_t b) : w(w_), h(h_), rgb(size_t(w_) * h_ * 3)
    {
        for (size_t i = 0; i < rgb.size(); i += 3) rgb[i] = r, rgb[i + 1] = g, rgb[i + 2] = b;
    }
    void Set(int x, int y, uint8_t r, uint8_t g, uint8_t b)
    {
        if (x < 0 || y < 0 || x >= w || y >= h) return;
        uint8_t* p = &rgb[(size_t(y) * w + x) * 3];
        p[0] = r, p[1] = g, p[2] = b;
    }
    void Blend(int x, int y, uint8_t r, uint8_t g, uint8_t b, double a)
    {
        if (x < 0 || y < 0 || x >= w || y >= h) return;
        uint8_t* p = &rgb[(size_t(y) * w + x) * 3];
        p[0] = uint8_t(p[0] + (r - p[0]) * a), p[1] = uint8_t(p[1] + (g - p[1]) * a), p[2] = uint8_t(p[2] + (b - p[2]) * a);
    }
    std::vector<uint8_t> Png() const
    {
        size_t len = 0;
        void* data = tdefl_write_image_to_png_file_in_memory_ex(rgb.data(), w, h, 3, &len, 6, MZ_FALSE);
        std::vector<uint8_t> out;
        if (data) out.assign(static_cast<uint8_t*>(data), static_cast<uint8_t*>(data) + len), mz_free(data);
        return out;
    }
};

void Heat(double t, uint8_t& r, uint8_t& g, uint8_t& b)
{
    static const double stops[][4] = {{0.0, 0, 0, 0}, {0.25, 60, 15, 100}, {0.5, 180, 40, 90}, {0.75, 250, 140, 30}, {1.0, 255, 255, 220}};
    t = std::clamp(t, 0.0, 1.0);
    int i = 0;
    while (i < 3 && t > stops[i + 1][0]) ++i;
    const double f = (t - stops[i][0]) / (stops[i + 1][0] - stops[i][0]);
    r = uint8_t(stops[i][1] + (stops[i + 1][1] - stops[i][1]) * f);
    g = uint8_t(stops[i][2] + (stops[i + 1][2] - stops[i][2]) * f);
    b = uint8_t(stops[i][3] + (stops[i + 1][3] - stops[i][3]) * f);
}

/// Frequency of a pixel column or row on a log axis of `size` pixels from kMinHz to kMaxHz.
double AxisHz(double pos, int size) { return kMinHz * std::pow(kMaxHz / kMinHz, pos / double(size - 1)); }
double AxisPos(double hz, int size) { return std::log(hz / kMinHz) / std::log(kMaxHz / kMinHz) * double(size - 1); }

/// Loudest bin (dB) between two frequencies, or the interpolated value when they share a bin.
double BandDb(const std::vector<double>& p, double binHz, double lo, double hi)
{
    const double a = lo / binHz, b = hi / binHz;
    if (std::floor(b) - std::ceil(a) < 0)
    {
        const size_t i = std::min(p.size() - 2, size_t(a));
        const double f = a - double(i);
        return Db(p[i] * (1 - f) + p[i + 1] * f);
    }
    double m = 0;
    for (size_t i = size_t(std::ceil(a)); i <= size_t(std::floor(b)) && i < p.size(); ++i) m = std::max(m, p[i]);
    return Db(m);
}

} // namespace

std::string NoteName(int note)
{
    static const char* names[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    const int n = std::clamp(note, 0, 127);
    return std::string(names[n % 12]) + std::to_string(n / 12 - 1);
}

bool ParseNoteName(const std::string& text, int& note)
{
    std::string s;
    for (char c : text)
        if (!std::isspace(static_cast<unsigned char>(c))) s += c;
    if (s.empty()) return false;
    if (std::all_of(s.begin(), s.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); }))
    {
        note = std::stoi(s);
        return note >= 0 && note <= 127;
    }
    static const int base[] = {9, 11, 0, 2, 4, 5, 7}; // A B C D E F G
    const char l = char(std::toupper(static_cast<unsigned char>(s[0])));
    if (l < 'A' || l > 'G') return false;
    int n = base[l - 'A'];
    size_t i = 1;
    if (i < s.size() && (s[i] == '#' || s[i] == 'b')) n += s[i] == '#' ? 1 : -1, ++i;
    if (i >= s.size()) return false;
    try
    {
        size_t used = 0;
        const int octave = std::stoi(s.substr(i), &used);
        if (i + used != s.size()) return false;
        note = (octave + 1) * 12 + n;
    }
    catch (...)
    {
        return false;
    }
    return note >= 0 && note <= 127;
}

nlohmann::json AnalyzeSound(const std::vector<float>& l, const std::vector<float>& r, int rate, const std::vector<Note>& notes)
{
    using nlohmann::json;
    const size_t frames = std::min(l.size(), r.size());
    json out;
    out["duration_s"] = Round(double(frames) / rate, 3);
    if (frames == 0) return out;

    // ---- levels and stereo
    double peak = 0, sl = 0, sr = 0, slr = 0, smid = 0, sside = 0;
    int clipped = 0;
    for (size_t i = 0; i < frames; ++i)
    {
        const double a = l[i], b = r[i];
        peak = std::max(peak, std::max(std::fabs(a), std::fabs(b)));
        if (std::fabs(a) >= 1.0 || std::fabs(b) >= 1.0) ++clipped;
        sl += a * a, sr += b * b, slr += a * b;
        smid += 0.25 * (a + b) * (a + b), sside += 0.25 * (a - b) * (a - b);
    }
    const double rms = std::sqrt((sl + sr) / (2.0 * double(frames)));
    out["level"] = {{"peak_dbfs", Round(AmpDb(peak), 1)}, {"rms_dbfs", Round(AmpDb(rms), 1)}, {"crest_db", Round(AmpDb(peak) - AmpDb(rms), 1)}, {"clipped_samples", clipped}};
    const bool silent = peak < kPreviewSilentPeak;
    out["silent"] = silent;
    out["stereo"] = {{"correlation", (sl > 0 && sr > 0) ? Round(slr / std::sqrt(sl * sr), 2) : 1.0},
                     {"side_to_mid_db", smid > 0 ? Round(Db(sside / smid), 1) : kFloorDb},
                     {"left_minus_right_db", (sl > 0 && sr > 0) ? Round(Db(sl / sr), 1) : 0.0}};
    if (silent) return out;

    // ---- envelope: RMS of 10 ms pieces
    // envelope: RMS of 30 ms windows every 10 ms (long enough to cover a few periods of a low note)
    const size_t piece = size_t(rate / 100), span = size_t(rate * 3 / 100);
    std::vector<double> env;
    for (size_t s = 0; s < frames; s += piece)
    {
        const size_t e = std::min(frames, s + span);
        double sum = 0;
        for (size_t i = s; i < e; ++i) sum += double(l[i]) * l[i] + double(r[i]) * r[i];
        env.push_back(AmpDb(std::sqrt(sum / (2.0 * double(e - s)))));
    }
    const size_t peakAt = size_t(std::max_element(env.begin(), env.end()) - env.begin());
    const double envPeak = env[peakAt];
    double firstStart = 0, firstEnd = double(frames) / rate, lastOff = 0;
    const Note* first = nullptr;
    for (const auto& n : notes)
    {
        if (!first || n.start < first->start) first = &n;
        lastOff = std::max(lastOff, n.start + n.length);
    }
    if (first) firstStart = first->start, firstEnd = first->start + first->length;
    json envj;
    envj["peak_rms_dbfs"] = Round(envPeak, 1);
    envj["peak_time_s"] = Round(double(peakAt) / 100.0, 2);
    {
        // attack: from the first piece 40 dB under the peak to the first within 3 dB of it
        size_t a = 0, b = peakAt;
        while (a < peakAt && env[a] < envPeak - 40) ++a;
        for (size_t i = a; i <= peakAt; ++i)
            if (env[i] >= envPeak - 3)
            {
                b = i;
                break;
            }
        envj["attack_ms"] = int((b - a) * 10);
    }
    if (first && first->length >= 0.3)
    {
        // sustain: the last quarter of the first note, relative to the peak; decay: until within 1 dB of it
        const size_t s = size_t((firstStart + first->length * 0.75) * 100), e = std::min(env.size(), size_t(firstEnd * 100));
        if (e > s)
        {
            double sum = 0;
            for (size_t i = s; i < e; ++i) sum += env[i];
            const double sustain = sum / double(e - s);
            envj["sustain_db"] = Round(sustain - envPeak, 1);
            size_t d = peakAt;
            while (d < e && env[d] > sustain + 1) ++d;
            envj["decay_ms"] = int((d - peakAt) * 10);
        }
    }
    if (!notes.empty())
    {
        // release: from the last note-off until 40 dB under the level there (null: still sounding at the end)
        const size_t off = std::min(env.size() - 1, size_t(lastOff * 100));
        size_t i = off;
        while (i < env.size() && env[i] > std::max(env[off] - 40, -90.0)) ++i;
        envj["release_ms"] = i < env.size() ? json(int((i - off) * 10)) : json(nullptr);
        envj["level_at_note_off_db"] = Round(env[off] - envPeak, 1);
    }
    {
        std::vector<json> pts;
        for (size_t i = 0; i < env.size(); i += 5) pts.push_back(json::array({Round(i / 100.0, 2), Round(std::max(env[i], -100.0), 1)}));
        envj["points_s_dbfs"] = Thin(pts, 48);
    }
    out["envelope"] = envj;

    // ---- spectrum of the first note held (or of everything)
    const auto mono = Mono(l, r);
    const size_t n = 8192;
    const double binHz = double(rate) / double(n);
    double from = 0, to = double(frames) / rate;
    bool single = false;
    double expected = 0;
    if (first)
    {
        from = firstStart + std::min(0.1, first->length * 0.3);
        to = std::min(firstEnd, from + 1.0);
        if (to - from < 0.05) to = std::min(double(frames) / rate, from + 0.25);
        single = std::none_of(notes.begin(), notes.end(), [&](const Note& o) { return &o != first && o.start < to && o.start + o.length > from; });
        if (single) expected = NoteHz(first->note);
    }
    const auto spec = MeanSpectrum(mono, size_t(from * rate), std::min(frames, size_t(to * rate)), n);
    json sj;
    sj["window_s"] = {Round(from, 2), Round(to, 2)};
    double total = 0, weighted = 0;
    const size_t lo = size_t(kMinHz / binHz), hi = std::min(spec.size() - 1, size_t(kMaxHz / binHz));
    for (size_t i = lo; i <= hi; ++i) total += spec[i], weighted += spec[i] * i * binHz;
    if (total > 0)
    {
        sj["centroid_hz"] = Round(weighted / total, 0);
        double acc = 0;
        size_t roll = lo;
        for (; roll <= hi && acc < 0.85 * total; ++roll) acc += spec[roll];
        sj["rolloff85_hz"] = Round(roll * binHz, 0);
        double logSum = 0, linSum = 0;
        int cnt = 0;
        for (size_t i = size_t(50 / binHz); i <= std::min(hi, size_t(16000 / binHz)); ++i) logSum += std::log(spec[i] + 1e-20), linSum += spec[i], ++cnt;
        sj["flatness"] = cnt ? Round(std::exp(logSum / cnt) / (linSum / cnt), 3) : 0.0;
        const double bands[][2] = {{20, 60}, {60, 250}, {250, 1000}, {1000, 4000}, {4000, 10000}, {10000, 20000}};
        const char* names[] = {"sub_20_60", "low_60_250", "low_mid_250_1k", "mid_1k_4k", "high_4k_10k", "air_10k_20k"};
        json bj;
        for (int b = 0; b < 6; ++b)
        {
            double e = 0;
            for (size_t i = size_t(bands[b][0] / binHz); i <= std::min(hi, size_t(bands[b][1] / binHz)); ++i) e += spec[i];
            bj[names[b]] = Round(Db(e / total), 1);
        }
        sj["band_energy_db"] = bj;
    }
    const double specMax = Db(*std::max_element(spec.begin() + lo, spec.begin() + hi + 1));
    if (expected > 0)
    {
        double f0 = 0, f0db = 0;
        sj["expected"] = NoteJson(expected);
        if (PeakIn(spec, binHz, expected * std::pow(2.0, -1.0 / 12), expected * std::pow(2.0, 1.0 / 12), f0, f0db) && f0db > specMax - 50)
        {
            sj["fundamental"] = NoteJson(f0);
            json h = json::array();
            double odd = 0, even = 0, hmax = kFloorDb;
            std::vector<std::pair<double, double>> hs;
            for (int k = 1; k <= 16 && k * f0 < std::min(kMaxHz, rate * 0.48); ++k)
            {
                double hz = 0, db = kFloorDb;
                PeakIn(spec, binHz, k * f0 * 0.985 - binHz, k * f0 * 1.015 + binHz, hz, db);
                hs.push_back({hz, db});
                hmax = std::max(hmax, db);
                (k % 2 ? odd : even) += std::pow(10.0, db / 10);
            }
            for (size_t k = 0; k < hs.size(); ++k) h.push_back({{"n", k + 1}, {"db", Round(std::max(hs[k].second - hmax, -100.0), 1)}});
            sj["harmonics_db"] = h;
            sj["odd_minus_even_db"] = even > 0 ? Round(Db(odd / even), 1) : 0.0;
        }
        else
            sj["fundamental"] = nullptr;
    }
    {
        // the strongest peaks: local maxima, 60 dB under the strongest at most
        std::vector<std::pair<double, size_t>> peaks;
        for (size_t i = std::max<size_t>(lo, 2); i + 2 <= hi; ++i)
            if (spec[i] > spec[i - 1] && spec[i] >= spec[i + 1] && spec[i] > spec[i - 2] && spec[i] >= spec[i + 2] && Db(spec[i]) > specMax - 60)
                peaks.push_back({spec[i], i});
        std::sort(peaks.begin(), peaks.end(), [](auto& a, auto& b) { return a.first > b.first; });
        json pj = json::array();
        for (size_t k = 0; k < peaks.size() && pj.size() < 10; ++k)
        {
            double hz = 0, db = 0;
            const size_t i = peaks[k].second;
            PeakIn(spec, binHz, (i - 1) * binHz, (i + 1) * binHz, hz, db);
            json p = NoteJson(hz);
            p["db"] = Round(std::min(0.0, db - specMax), 1);
            pj.push_back(p);
        }
        sj["top_peaks"] = pj;
        // the lowest peak within 24 dB of the strongest: as a rule the pitch heard (an octave
        // shift, a sub oscillator or a detuned patch shows here)
        size_t lowest = SIZE_MAX;
        for (const auto& pk : peaks)
            if (Db(pk.first) >= specMax - 24 && pk.second < lowest) lowest = pk.second;
        if (lowest != SIZE_MAX)
        {
            double hz = 0, db = 0;
            PeakIn(spec, binHz, (lowest - 1) * binHz, (lowest + 1) * binHz, hz, db);
            sj["lowest_strong_peak"] = NoteJson(hz);
        }
    }
    out["spectrum"] = sj;

    // ---- brightness over time: spectral centroid of 2048-sample frames every 50 ms
    {
        std::vector<nlohmann::json> pts;
        const size_t hop = size_t(rate / 20), m = 2048;
        for (size_t s = 0; s + m <= frames; s += hop)
        {
            double e = 0;
            for (size_t i = s; i < s + m; ++i) e += double(mono[i]) * mono[i];
            if (AmpDb(std::sqrt(e / m)) < -60) continue;
            const auto p = PowerSpectrum(mono, (long long)s, m);
            const double bh = double(rate) / m;
            double t = 0, w = 0;
            for (size_t i = size_t(kMinHz / bh); i < p.size() && i * bh <= kMaxHz; ++i) t += p[i], w += p[i] * i * bh;
            if (t > 0) pts.push_back(json::array({Round(double(s + m / 2) / rate, 2), Round(w / t, 0)}));
        }
        out["brightness_over_time_s_hz"] = Thin(pts, 40);
    }
    return out;
}

std::vector<uint8_t> SpectrogramPng(const std::vector<float>& l, const std::vector<float>& r, int rate, int width, int height)
{
    const auto mono = Mono(l, r);
    const size_t n = 4096;
    const double binHz = double(rate) / n, dur = double(mono.size()) / rate;
    std::vector<std::vector<double>> cols(size_t(width), std::vector<double>(size_t(height), kFloorDb));
    double top = kFloorDb;
    for (int x = 0; x < width; ++x)
    {
        const double t = width > 1 ? dur * x / (width - 1) : 0;
        const auto p = PowerSpectrum(mono, (long long)(t * rate) - (long long)n / 2, n);
        for (int y = 0; y < height; ++y)
        {
            const double pos = double(height - 1 - y);
            const double db = BandDb(p, binHz, AxisHz(pos - 0.5, height), AxisHz(pos + 0.5, height));
            cols[size_t(x)][size_t(y)] = db;
            top = std::max(top, db);
        }
    }
    Image img(width, height, 0, 0, 0);
    for (int x = 0; x < width; ++x)
        for (int y = 0; y < height; ++y)
        {
            uint8_t cr, cg, cb;
            Heat((cols[size_t(x)][size_t(y)] - top + kPictureRangeDb) / kPictureRangeDb, cr, cg, cb);
            img.Set(x, y, cr, cg, cb);
        }
    for (int c = 1; c <= 9; ++c)
    {
        const int y = height - 1 - int(std::lround(AxisPos(NoteHz(12 * (c + 1)), height)));
        for (int x = 0; x < width; x += 2) img.Blend(x, y, 255, 255, 255, 0.3);
    }
    for (double t = 0.5; t < dur; t += 0.5)
    {
        const int x = int(std::lround(t / dur * (width - 1)));
        for (int y = 0; y < height; y += 2) img.Blend(x, y, 255, 255, 255, 0.3);
    }
    return img.Png();
}

std::vector<uint8_t> SpectrumPng(const std::vector<float>& l, const std::vector<float>& r, int rate, double from, double to, double expectedHz, int width, int height)
{
    const auto mono = Mono(l, r);
    const size_t n = 8192;
    const double binHz = double(rate) / n;
    const size_t a = std::min(mono.size(), size_t(std::max(0.0, from) * rate)), b = std::min(mono.size(), size_t(std::max(from, to) * rate));
    const auto spec = MeanSpectrum(mono, a, std::max(a + 1, b), n);
    std::vector<double> col(static_cast<size_t>(width));
    double top = kFloorDb;
    for (int x = 0; x < width; ++x)
    {
        col[size_t(x)] = BandDb(spec, binHz, AxisHz(x - 0.5, width), AxisHz(x + 0.5, width));
        top = std::max(top, col[size_t(x)]);
    }
    Image img(width, height, 18, 18, 24);
    for (int c = 1; c <= 9; ++c)
    {
        const int x = int(std::lround(AxisPos(NoteHz(12 * (c + 1)), width)));
        for (int y = 0; y < height; ++y) img.Set(x, y, 50, 50, 62);
    }
    // the top strip is for the harmonic ticks; the plot is below it
    const int strip = 16, plotH = height - strip;
    for (int x = 0; x < width; ++x) img.Set(x, strip - 1, 50, 50, 62);
    for (int d = 10; d < 100; d += 10)
    {
        const int y = strip + int(std::lround(d / 100.0 * (plotH - 1)));
        for (int x = 0; x < width; ++x) img.Set(x, y, 50, 50, 62);
    }
    int prev = -1;
    for (int x = 0; x < width; ++x)
    {
        const double rel = std::clamp(col[size_t(x)] - top, -100.0, 0.0);
        const int y = strip + int(std::lround(-rel / 100.0 * (plotH - 1)));
        for (int yy = y + 1; yy < height; ++yy) img.Blend(x, yy, 60, 120, 180, 0.35);
        const int y0 = prev < 0 ? y : std::min(prev, y), y1 = prev < 0 ? y : std::max(prev, y);
        for (int yy = y0; yy <= y1; ++yy) img.Set(x, yy, 140, 210, 255);
        prev = y;
    }
    if (expectedHz > 0)
        for (int k = 1; k * expectedHz <= kMaxHz && k <= 32; ++k)
        {
            const int x = int(std::lround(AxisPos(k * expectedHz, width)));
            for (int y = k == 1 ? 0 : 6; y < strip - 2; ++y) img.Set(x, y, 255, 180, 60);
        }
    return img.Png();
}

} // namespace scc::host
