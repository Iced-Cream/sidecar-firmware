"""ls2lib (LS2, 2026-11-29): how much of a stem is in MASTER, from a take's segments (sb1lib's {name: [floats]} at 48 kHz).

component_db(master, stem): the stem, best-lagged (within +-maxlag_ms: the Pi's OUT to the box's IN round trip), fitted to MASTER
by least squares jointly with the other stems given; returns the fitted part's RMS against MASTER's RMS, in dB (0 dB: MASTER is
all that stem; -60 dB and below: none of it). Pure numpy."""
import math
import numpy as np

SR = 48000


def _a(x):
    return np.asarray(x, dtype=np.float64)


def rms(x):
    x = _a(x)
    return math.sqrt(float(np.mean(x * x))) if x.size else 0.0


def db(r):
    return 20 * math.log10(r) if r > 0 else -999.0


def best_lag(m, s, maxlag):
    """the lag (samples, s delayed by it) where |xcorr(m, s)| peaks, 0..maxlag (MASTER comes back after the Pi's OUT)."""
    n = 1 << int(math.ceil(math.log2(len(m) + len(s))))
    c = np.fft.irfft(np.fft.rfft(m, n) * np.conj(np.fft.rfft(s, n)), n)
    lags = np.arange(0, maxlag + 1)
    return int(lags[int(np.argmax(np.abs(c[lags])))])


def shift(s, k, n):
    out = np.zeros(n)
    if k < n:
        out[k:] = s[:n - k]
    return out


def components(master, stems, maxlag_ms=40.0):
    """{name: (dB of that stem's fitted part against MASTER, lag ms)} with every stem fitted jointly."""
    m = _a(master)
    names = [k for k in stems if len(stems[k])]
    n = min([len(m)] + [len(stems[k]) for k in names])
    if n < SR // 2 or rms(m[:n]) == 0:
        return {}
    m = m[:n]
    maxlag = int(maxlag_ms * SR / 1000)
    cols, lags = [], {}
    for k in names:
        s = _a(stems[k])[:n]
        lags[k] = best_lag(m, s, maxlag)
        cols.append(shift(s, lags[k], n))
    A = np.stack(cols, axis=1)
    coef, *_ = np.linalg.lstsq(A, m, rcond=None)
    rm = rms(m)
    return dict((k, (db(rms(A[:, i] * coef[i]) / rm), lags[k] * 1000.0 / SR)) for i, k in enumerate(names))


def steady_db(x, win_s=0.1):
    """max - min of the 100 ms RMS windows over x, in dB (a sustained voice: small)."""
    x = _a(x)
    w = int(win_s * SR)
    v = [db(rms(x[i:i + w])) for i in range(0, len(x) - w + 1, w)]
    return (max(v) - min(v)) if len(v) >= 2 else 999.0, v
