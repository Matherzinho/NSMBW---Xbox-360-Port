    // Resample's work for one voice in a single pass, the accelerator's and the converter's state in locals: on the
    // Xenon, Accelerator::ReadSample's stores to the PB after every sample and the converter's 4-sample ring in memory
    // each came straight back as loads (load-hit-store, ~40 cycles each), ~350 cycles a sample. The same arithmetic
    // as Accelerator::ReadSample and ResampleAudio; false for the converter types it doesn't cover.
    static bool ResampleFast(AXPBWii& pb, int16_t* out, uint32_t count, const int16_t* drom) {
        const uint16_t srcType = pb.src_type;
        const int16_t* const coeffs = VoiceCoefficients(drom, pb.coef_select);
        const bool poly = coeffs && srcType == 0;
        if (!poly && srcType != 0 && srcType != 1) {
            return false;
        }
        const uint32_t start = Hilo(pb.audio_addr.loop_addr_hi, pb.audio_addr.loop_addr_lo) & 0x3fffffffu;
        const uint32_t end = Hilo(pb.audio_addr.end_addr_hi, pb.audio_addr.end_addr_lo) & 0x3fffffffu;
        uint32_t cur = Hilo(pb.audio_addr.cur_addr_hi, pb.audio_addr.cur_addr_lo) & 0xbfffffffu;
        const uint32_t format = pb.audio_addr.sample_format;
        const uint32_t size = format & 3u, decode = (format >> 2) & 3u;
        const uint32_t gainScale = (format >> 4) & 3u;
        const uint32_t gainShift = gainScale == 1 ? 0 : (gainScale == 2 ? 16 : 11);
        const int32_t gain = static_cast<int16_t>(pb.adpcm.gain);
        const bool looping = pb.audio_addr.looping != 0;
        const bool stream = pb.is_stream == 1;
        uint32_t ps = pb.adpcm.pred_scale & 0x7f;
        int32_t yn1 = pb.adpcm.yn1, yn2 = pb.adpcm.yn2;
        int32_t c1 = pb.adpcm.coefs[((ps >> 4) & 7) * 2], c2 = pb.adpcm.coefs[((ps >> 4) & 7) * 2 + 1];
        bool stopped = false, read = false;
        AramWindow win{};
        auto byteAt = [&win](uint32_t a) __attribute__((always_inline)) -> uint32_t {
            if (a - win.begin < win.end - win.begin) {
                return win.host[a - win.begin];
            }
            if (ResolveAramWindow(a, win)) {
                return win.host[a - win.begin];
            }
            return ReadAramByteSlow(a);
        };
        auto next = [&]() __attribute__((always_inline)) -> int32_t {
            if (stopped) {
                return 0;
            }
            read = true;
            uint32_t raw;
            if (size == 0) {
                const uint32_t b = byteAt(cur >> 1);
                raw = (cur & 1) ? (b & 0xf) : (b >> 4);
            } else if (size == 1) {
                raw = byteAt(cur);
            } else if (size == 2) {
                raw = (byteAt(cur * 2) << 8) | byteAt(cur * 2 + 1);
            } else {
                raw = 0;
            }
            int32_t value;
            uint32_t step = 2;
            if (decode == 0) {
                raw &= 0xf;
                const int32_t nibble = raw >= 8 ? static_cast<int32_t>(raw) - 16 : static_cast<int32_t>(raw);
                const int32_t decoded = (1 << (ps & 0xf)) * nibble + ((0x400 + c1 * yn1 + c2 * yn2) >> 11);
                value = decoded < -0x7fff ? -0x7fff : (decoded > 0x7fff ? 0x7fff : decoded);
                yn2 = yn1;
                yn1 = value;
                ++cur;
                if ((end & 0xf) == 0 && cur == end) {
                    cur = start + 1;
                } else if ((end & 0xf) == 1 && cur == end - 1) {
                    cur = start;
                } else if ((cur & 15) == 0) {
                    ps = byteAt((cur & ~15u) >> 1) & 0x7f;
                    c1 = pb.adpcm.coefs[((ps >> 4) & 7) * 2];
                    c2 = pb.adpcm.coefs[((ps >> 4) & 7) * 2 + 1];
                    cur += 2;
                    step += 2;
                }
            } else {
                const int32_t pcm = static_cast<int16_t>(raw);
                value = static_cast<int16_t>(((gain * pcm) >> gainShift) + ((c1 * yn1) >> gainShift) +
                                             ((c2 * yn2) >> gainShift));
                yn2 = yn1;
                yn1 = value;
                if (decode != 1) {
                    ++cur;
                }
            }
            if (cur == end + step - 1) {
                cur = start;
                stopped = true;
                if (looping) {
                    ps = pb.adpcm_loop_info.pred_scale & 0x7f;
                    c1 = pb.adpcm.coefs[((ps >> 4) & 7) * 2];
                    c2 = pb.adpcm.coefs[((ps >> 4) & 7) * 2 + 1];
                    if (!stream) {
                        yn1 = static_cast<int16_t>(pb.adpcm_loop_info.yn1);
                        yn2 = static_cast<int16_t>(pb.adpcm_loop_info.yn2);
                    }
                    stopped = false;
                } else {
                    pb.running = 0;
                }
            }
            cur &= 0xbfffffffu;
            return value;
        };
        // The converter's last four input samples, oldest first.
        int32_t s0 = pb.src.last_samples[0], s1 = pb.src.last_samples[1], s2 = pb.src.last_samples[2],
                s3 = pb.src.last_samples[3];
        uint32_t pos = pb.src.cur_addr_frac;
        const uint32_t ratio = Hilo(pb.src.ratio_hi, pb.src.ratio_lo);
        for (uint32_t i = 0; i < count; ++i) {
            pos += ratio;
            while (pos >= 0x10000u) {
                const int32_t v = next();
                s0 = s1;
                s1 = s2;
                s2 = s3;
                s3 = v;
                pos -= 0x10000u;
            }
            if (poly) {
                const int16_t* c = coeffs + ((((pos & 0xffffu) >> 9) << 2) & 0xffffu);
                const int64_t acc = static_cast<int64_t>(s0) * c[0] + static_cast<int64_t>(s1) * c[1] +
                                    static_cast<int64_t>(s2) * c[2] + static_cast<int64_t>(s3) * c[3];
                const int64_t r = acc >> 15;
                out[i] = static_cast<int16_t>(r < -0x8000 ? -0x8000 : (r > 0x7fff ? 0x7fff : r));
            } else {
                const uint32_t frac = pos & 0xffffu;
                if (frac == 0) {
                    out[i] = static_cast<int16_t>(s0);
                } else {
                    out[i] = static_cast<int16_t>((s0 * static_cast<int32_t>(static_cast<uint16_t>(-frac)) +
                                                   s1 * static_cast<int32_t>(frac)) >> 16);
                }
            }
        }
        pb.src.last_samples[0] = static_cast<int16_t>(s0);
        pb.src.last_samples[1] = static_cast<int16_t>(s1);
        pb.src.last_samples[2] = static_cast<int16_t>(s2);
        pb.src.last_samples[3] = static_cast<int16_t>(s3);
        pb.src.cur_addr_frac = static_cast<uint16_t>(pos & 0xffffu);
        if (read) {
            pb.audio_addr.cur_addr_hi = static_cast<uint16_t>(cur >> 16);
            pb.audio_addr.cur_addr_lo = static_cast<uint16_t>(cur);
            pb.adpcm.yn1 = static_cast<int16_t>(yn1);
            pb.adpcm.yn2 = static_cast<int16_t>(yn2);
            pb.adpcm.pred_scale = static_cast<uint16_t>(ps);
        }
        return true;
    }
