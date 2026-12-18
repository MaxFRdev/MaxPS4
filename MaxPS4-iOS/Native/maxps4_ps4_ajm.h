#pragma once
// libSceAjm (the PS4's audio decoder) for MP3, decoded on the host with
// minimp3 (CC0, minimp3.h), and ATRAC9 (AT9, the PS4's own format), with
// LibAtrac9 (MIT, maxps4_atrac9.h). Call of Duty: Modern Warfare Remastered
// plays its menu music and much of its sound through MP3.
//
// The batch helpers (sceAjmBatchJobRunBufferRa, RunSplitBufferRa,
// ControlBufferRa, InlineBuffer) are HLE too, so the batch the game builds is
// in MaxPS4's own compact layout and is only read back here:
// sceAjmBatchStartBuffer runs it at once and sceAjmBatchWait has nothing to
// wait for. A record is no larger than the console's own job (the game sizes
// its batch buffer for those). As the console's helpers do, a run job keeps
// only its run and sideband flags (no RESET, INITIALIZE or RESAMPLE).
//
// Job flags (u64): version 0-2, codec 3-10, run flags 11-12 (GET_CODEC_INFO,
// MULTIPLE_FRAMES), control flags 13-15 (RESET, INITIALIZE, RESAMPLE),
// sideband flags 45-47 (GAPLESS_DECODE, FORMAT, STREAM). The sideband output
// is the 8-byte result, then in this order when asked: stream (consumed and
// written bytes, total samples), format, gapless decode, multiple frames,
// codec info. A control job's sideband input is, in this order and when its
// flag asks: format (24 bytes, ignored), gapless decode, resample (8 bytes,
// ignored), initialize (AT9: its 4 configuration bytes, 4 reserved).
//
// AT9 follows shadPS4's AjmAt9Decoder: a run decodes whole frames, needs the
// rest of the current superframe as input (PARTIAL_INPUT otherwise) and room
// for the next frame's samples (NOT_ENOUGH_ROOM), skips a superframe's
// padding at its end, and honours the gapless range (samples skipped at the
// start, total samples) the control job or the RIFF header's fact chunk set.
// Instance codec flags: bit 0 parse a RIFF header, bit 8 planar output.
#include "maxps4_ps4_guest_memory.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

// The decoders' code is compiled once, in maxps4_ps4_libkernel.cpp.
#include "minimp3.h"

namespace maxps4 {

// One ATRAC9 decoder (maxps4_atrac9.h, compiled once in maxps4_ps4_libkernel.cpp).
class PS4At9Decoder {
public:
    virtual ~PS4At9Decoder() = default;
    // Null when the 4 configuration bytes (an AT9 file's, from its fmt chunk)
    // are not a valid ATRAC9 configuration.
    static std::unique_ptr<PS4At9Decoder> create(const uint8_t config[4]);
    // One frame from in[0, size), zero bits past it: frame_samples x channels
    // values of `format` (0 S16, 1 S32, else float) into out, interleaved
    // unless planar, and `used`, the frame's bytes. LibAtrac9's status: 0 when
    // the frame decoded.
    virtual uint32_t decode(const uint8_t* in, size_t size, uint32_t format, bool planar, uint8_t* out, size_t& used) = 0;
    uint32_t channels = 0, rate = 0, frame_samples = 0, frames_in_superframe = 1, superframe_bytes = 0;
};

class PS4Ajm final {
public:
    explicit PS4Ajm(PS4GuestMemory& memory) : memory_(memory) {}

    // AjmResult bits written to the sideband's result word.
    static constexpr int32_t result_not_initialized = 0x1, result_invalid_data = 0x2, result_invalid_parameter = 0x4,
        result_partial_input = 0x8, result_not_enough_room = 0x10, result_codec_error = 0x40000000,
        result_fatal = int32_t(0x80000000u);
    static constexpr int32_t error_invalid_parameter = int32_t(0x80930005u), error_invalid_context = int32_t(0x80930002u);

    void reset() { std::lock_guard g(lock_); instances_.clear(); next_ = 0; }

    int64_t initialize(uint64_t context_out) {
        const uint32_t context = 1;
        return context_out && memory_.write(context_out, &context, 4) ? 0 : error_invalid_parameter;
    }
    // InstanceCreate(context, codec, AjmInstanceFlags, u32* instance): codec
    // 0 MP3, 1 AT9; flags bits 3-6 channels, 7-9 sample format (0 S16, 1 S32,
    // 2 float), 10 gapless loop, 32-59 the codec's flags.
    int64_t instance_create(uint32_t codec, uint64_t flags, uint64_t instance_out) {
        if (!instance_out || codec > 1) return error_invalid_parameter; // MP3 and AT9
        std::lock_guard g(lock_);
        auto state = std::make_unique<Instance>();
        mp3dec_init(&state->decoder);
        state->codec = codec;
        state->format = uint32_t((flags >> 7) & 7);
        state->channels = uint32_t((flags >> 3) & 15);
        state->gapless_loop = (flags >> 10) & 1;
        state->at9_flags = uint32_t(flags >> 32) & 0x0fffffffu;
        const uint32_t id = (codec << 14) | (++next_ & 0x3fff);
        if (!memory_.write(instance_out, &id, 4)) return error_invalid_parameter;
        instances_[id] = std::move(state);
        return 0;
    }
    int64_t instance_destroy(uint32_t id) { std::lock_guard g(lock_); instances_.erase(id); return 0; }

    // The batch helpers: write one record at `position`, return past it.
    uint64_t job_run(uint64_t position, uint32_t instance, uint64_t flags, uint64_t input, uint64_t input_size,
                     uint64_t output, uint64_t output_size, uint64_t sideband, uint64_t sideband_size) {
        RunRecord r{};
        r.magic_kind = magic | kind_run; r.instance = instance; r.flags = flags & run_flags_mask;
        r.input = input; r.output = output; r.sideband = sideband;
        r.input_size = uint32_t(std::min<uint64_t>(input_size, UINT32_MAX));
        r.output_size = uint32_t(std::min<uint64_t>(output_size, UINT32_MAX));
        r.sideband_size = uint32_t(std::min<uint64_t>(sideband_size, UINT32_MAX));
        return position && memory_.write(position, &r, sizeof r) ? position + sizeof r : 0;
    }
    uint64_t job_control(uint64_t position, uint32_t instance, uint64_t flags, uint64_t sideband_in,
                         uint64_t sideband_in_size, uint64_t sideband_out, uint64_t sideband_out_size) {
        ControlRecord r{};
        r.magic_kind = magic | kind_control; r.instance = instance; r.flags = flags;
        r.sideband_in = sideband_in; r.sideband_out = sideband_out;
        r.sideband_in_size = uint32_t(std::min<uint64_t>(sideband_in_size, UINT32_MAX));
        r.sideband_out_size = uint32_t(std::min<uint64_t>(sideband_out_size, UINT32_MAX));
        return position && memory_.write(position, &r, sizeof r) ? position + sizeof r : 0;
    }
    // RunSplitBufferRa: the input and output in several buffers, AjmBuffer
    // arrays (address, size) the record keeps: a 32-byte head, 16 bytes a
    // buffer, as the console's job (8 bytes of job, flags and 16 a buffer,
    // sideband and return address).
    uint64_t job_run_split(uint64_t position, uint32_t instance, uint64_t flags, uint64_t inputs, uint64_t input_count,
                           uint64_t outputs, uint64_t output_count, uint64_t sideband, uint64_t sideband_size) {
        if (!position || input_count > 64 || output_count > 64) return 0;
        SplitRecord r{};
        r.magic_kind = magic | kind_split; r.instance = instance; r.flags = flags & run_flags_mask;
        r.sideband = sideband; r.sideband_size = uint32_t(std::min<uint64_t>(sideband_size, UINT32_MAX));
        r.inputs = uint16_t(input_count); r.outputs = uint16_t(output_count);
        std::vector<uint8_t> buffers((input_count + output_count) * 16);
        if (input_count && !memory_.read(inputs, buffers.data(), input_count * 16)) return 0;
        if (output_count && !memory_.read(outputs, buffers.data() + input_count * 16, output_count * 16)) return 0;
        if (!memory_.write(position, &r, sizeof r)) return 0;
        if (!buffers.empty() && !memory_.write(position + sizeof r, buffers.data(), buffers.size())) return 0;
        return position + sizeof r + buffers.size();
    }
    // InlineBuffer(position, data, size, const void** copy): the data copied
    // into the batch (sideband input for a later job), 8-byte aligned.
    uint64_t job_inline(uint64_t position, uint64_t data, uint64_t size, uint64_t copy_out) {
        if (!position || size > (1u << 16)) return 0;
        const uint32_t aligned = uint32_t((size + 7) & ~uint64_t(7));
        const uint32_t head[2] = {magic | kind_inline, aligned};
        std::vector<uint8_t> bytes(aligned, 0);
        if (size && !memory_.read(data, bytes.data(), size_t(size))) return 0;
        if (!memory_.write(position, head, sizeof head) || (aligned && !memory_.write(position + 8, bytes.data(), aligned))) return 0;
        const uint64_t copy = position + 8;
        if (copy_out) memory_.write(copy_out, &copy, 8);
        return position + 8 + aligned;
    }
    // BatchStartBuffer(context, batch, size, priority, AjmBatchError*, u32* id).
    int64_t batch_start(uint64_t batch, uint64_t size, uint64_t batch_id_out) {
        if (!batch || size > (1u << 20)) return error_invalid_parameter;
        std::vector<uint8_t> bytes(static_cast<size_t>(size));
        if (size && !memory_.read(batch, bytes.data(), bytes.size())) return error_invalid_parameter;
        std::lock_guard g(lock_);
        for (size_t at = 0; at + 4 <= bytes.size();) {
            uint32_t head = 0;
            std::memcpy(&head, bytes.data() + at, 4);
            if ((head & ~0xffu) != magic) break; // not one of ours: the end
            if ((head & 0xff) == kind_run && at + sizeof(RunRecord) <= bytes.size()) {
                RunRecord r; std::memcpy(&r, bytes.data() + at, sizeof r);
                run(run_job(r)); at += sizeof r; ++jobs_;
            } else if ((head & 0xff) == kind_control && at + sizeof(ControlRecord) <= bytes.size()) {
                ControlRecord r; std::memcpy(&r, bytes.data() + at, sizeof r);
                control(r); at += sizeof r; ++jobs_;
            } else if ((head & 0xff) == kind_split && at + sizeof(SplitRecord) <= bytes.size()) {
                SplitRecord r; std::memcpy(&r, bytes.data() + at, sizeof r);
                const size_t buffers = (size_t(r.inputs) + r.outputs) * 16;
                if (bytes.size() - at - sizeof r < buffers) break;
                run(split_job(r, bytes.data() + at + sizeof r)); at += sizeof r + buffers; ++jobs_;
            } else if ((head & 0xff) == kind_inline && at + 8 <= bytes.size()) {
                uint32_t length = 0;
                std::memcpy(&length, bytes.data() + at + 4, 4);
                if (bytes.size() - at - 8 < length) break;
                at += 8 + length;
            } else break;
        }
        const uint32_t id = ++batches_;
        if (batch_id_out) memory_.write(batch_id_out, &id, 4);
        return 0;
    }
    // DecMp3ParseFrame(stream, size, parse_ofl, AjmDecMp3ParseFrame*): the
    // layer III header at the stream's start (40 bytes out: u64 frame size,
    // channels, samples per channel, bitrate, rate, encoder delay, frames,
    // total samples, the tag found), and with parse_ofl the stream's tag, as
    // shadPS4 reads it: Xing/Info with LAME's delay and padding, VBRI (with a
    // following FGH), or Sony's FGH.
    int64_t parse_mp3_frame(uint64_t stream, uint32_t size, int32_t parse_ofl, uint64_t out) {
        if (!stream || !out || size < 4) return error_invalid_parameter;
        std::vector<uint8_t> bytes(std::min<size_t>(size, 8192));
        if (!memory_.read(stream, bytes.data(), bytes.size())) return error_invalid_parameter;
        Mp3Frame f;
        if (!parse_mp3(bytes.data(), bytes.size(), parse_ofl != 0, true, f)) return error_invalid_parameter;
        uint8_t wire[40] = {};
        std::memcpy(wire, &f.frame_size, 8);
        const uint32_t fields[8] = {f.channels, f.samples, f.bitrate, f.rate, f.encoder_delay, f.frames, f.total, f.tag};
        std::memcpy(wire + 8, fields, sizeof fields);
        return memory_.write(out, wire, sizeof wire) ? 0 : error_invalid_parameter;
    }
    // Decoded so far, for the report.
    uint64_t jobs() const { return jobs_; }
    uint64_t samples() const { return samples_; }
    // How runs ended, and the last one's sizes, for the report.
    std::string note() {
        std::lock_guard g(lock_);
        char text[320];
        std::snprintf(text, sizeof text, "%llu lancements, %llu sans trame (%llu place insuffisante, %llu entrée partielle, %llu instance inconnue), %llu contrôles · dernier : entrée %u octets, sortie %u octets, %u trames, %u canaux, %u Hz, format %u, drapeaux 0x%llx, résultat 0x%x",
                      (unsigned long long)runs_, (unsigned long long)empty_, (unsigned long long)room_, (unsigned long long)partial_,
                      (unsigned long long)unknown_, (unsigned long long)controls_, last_.input_size, last_.output_size, last_.frames,
                      last_.channels, last_.rate, last_.format, (unsigned long long)last_.flags, unsigned(last_.result));
        std::string out = text;
        if (at9_runs_) {
            std::snprintf(text, sizeof text, " · AT9 : %llu lancements, %llu trames, %llu erreurs (dernière 0x%x)",
                          (unsigned long long)at9_runs_, (unsigned long long)at9_frames_, (unsigned long long)at9_errors_,
                          unsigned(at9_last_error_));
            out += text;
        }
        return out;
    }

private:
    struct Mp3Frame {
        uint64_t frame_size = 0;
        uint32_t channels = 0, samples = 0, bitrate = 0, rate = 0, encoder_delay = 0, frames = 0, total = 0;
        uint32_t tag = 0; // 0 none, 1 LAME, 2 VBRI, 3 FGH, 4 VBRI and FGH
    };
    static uint32_t big(const uint8_t* p, size_t n) {
        uint32_t v = 0;
        for (size_t i = 0; i < n; ++i) v = (v << 8) | p[i];
        return v;
    }
    // An MPEG audio header at p[0, size); `layer3` refuses layers I and II.
    static bool parse_mp3(const uint8_t* p, size_t size, bool tags, bool layer3, Mp3Frame& f) {
        static constexpr uint32_t rates[4][4] = {{11025, 12000, 8000, 0}, {}, {22050, 24000, 16000, 0}, {44100, 48000, 32000, 0}};
        static constexpr uint16_t kbps[4][16] = {
            {0, 8, 16, 24, 32, 40, 48, 56, 64, 0, 0, 0, 0, 0, 0, 0}, {},
            {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0},
            {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0}};
        if (size < 4) return false;
        const uint32_t h = big(p, 4);
        const uint32_t version = h >> 19 & 3, layer = h >> 17 & 3, crc = !(h >> 16 & 1);
        if ((h >> 21) != 0x7ff || (layer3 && layer != 1)) return false;
        f = {};
        f.rate = rates[version][h >> 10 & 3];
        f.bitrate = uint32_t(kbps[version][h >> 12 & 15]) * 1000;
        if (!f.rate || !f.bitrate) return false;
        const bool mono = (h >> 6 & 3) == 3, v1 = version == 3;
        f.channels = mono ? 1 : 2;
        f.samples = v1 ? 1152 : 576;
        f.frame_size = (v1 ? 144ull : 72ull) * f.bitrate / f.rate + (h >> 9 & 1);
        if (!tags) return true;
        // The side information, then the granules' main data: a tag frame has none.
        const size_t end = std::min<size_t>(size, size_t(f.frame_size));
        if (end <= 4) return true;
        const uint8_t* data = p + 4;
        const size_t available = end - 4;
        size_t bit = crc ? 16 : 0;
        auto read = [&](unsigned n) {
            uint32_t v = 0;
            for (unsigned i = 0; i < n; ++i, ++bit)
                v = (v << 1) | (bit / 8 < available ? (data[bit / 8] >> (7 - bit % 8)) & 1u : 0u);
            return v;
        };
        bit += v1 ? (mono ? 18 : 20) : (mono ? 9 : 10);
        uint32_t main_bits = 0;
        for (unsigned granule = 0; granule < (v1 ? 2u : 1u); ++granule)
            for (unsigned c = 0; c < f.channels; ++c) { main_bits += read(12); bit += v1 ? 47 : 51; }
        bit += main_bits;
        const size_t skip = (bit + 7) / 8;
        const uint8_t* at = skip > available ? p + end : data + skip;
        const uint8_t* last = p + end;
        if (at + 8 <= last && (!std::memcmp(at, "Xing", 4) || !std::memcmp(at, "Info", 4))) {
            const uint8_t flags = at[7];
            const uint8_t* field = at + 8;
            uint32_t frames = 0;
            if (flags & 1) {
                if (field + 4 > last) return true;
                frames = big(field, 4); f.frames = frames; field += 4;
            }
            for (const auto& [mask, bytes] : {std::pair{2, 4}, std::pair{4, 100}, std::pair{8, 4}})
                if (flags & mask) { field += bytes; if (field > last) return true; }
            if (field + 0x18 <= last && !std::memcmp(field, "LAME", 4)) {
                const uint32_t delay = uint32_t(field[0x15]) << 4 | field[0x16] >> 4;
                const uint32_t padding = uint32_t(field[0x16] & 15) << 8 | field[0x17];
                if ((flags & 1) && frames) f.total = frames * f.samples - (delay + padding);
                f.encoder_delay = f.samples + delay + 529;
                f.tag = 1;
            }
        } else if (at + 26 <= last && !std::memcmp(at, "VBRI", 4)) {
            f.encoder_delay = big(at + 6, 2);
            f.tag = 2;
            Mp3Frame next;
            if (f.frame_size <= size && parse_mp3(p + f.frame_size, size - size_t(f.frame_size), true, false, next) && next.tag == 3) {
                f.encoder_delay += next.encoder_delay;
                f.total = next.total;
                f.tag = 4;
            }
        } else if (at + 10 <= last) {
            // FGH: 0xb4, u16 delay, u32 total samples (big-endian), checked by a CRC-8.
            while (at + 9 < last && *at != 0xb4) ++at;
            if (at + 9 < last && *at == 0xb4) {
                uint8_t check = 0xff;
                for (int i = 0; i < 9; ++i)
                    for (int j = 7; j >= 0; --j)
                        check = uint8_t(((check >> 7) & 1) != ((at[i] >> j) & 1) ? check * 2 : (check * 2) ^ 0x45);
                if (at[9] == check) { f.encoder_delay = big(at + 1, 2); f.total = big(at + 3, 4); f.tag = 3; }
            }
        }
        return true;
    }
    static constexpr uint32_t magic = 0x414a4d00u, kind_run = 1, kind_control = 2, kind_split = 3, kind_inline = 4;
    // A run job's flags as the console's helpers keep them: sideband (45-47),
    // run (11-12), codec and revision (0-10).
    static constexpr uint64_t run_flags_mask = 0x0000e00000001fffull;
    struct RunRecord {
        uint32_t magic_kind, instance; uint64_t flags, input, output, sideband;
        uint32_t input_size, output_size, sideband_size, pad;
    };
    struct ControlRecord {
        uint32_t magic_kind, instance; uint64_t flags, sideband_in, sideband_out;
        uint32_t sideband_in_size, sideband_out_size;
    };
    struct SplitRecord {
        uint32_t magic_kind, instance; uint64_t flags, sideband;
        uint32_t sideband_size; uint16_t inputs, outputs;
    };
    static_assert(sizeof(RunRecord) == 56 && sizeof(ControlRecord) == 40 && sizeof(SplitRecord) == 32);
    // A run job as decoding sees it: the input read (from one buffer or
    // several), the output buffers to fill in order.
    struct Job {
        uint32_t instance = 0, sideband_size = 0, input_size = 0, output_size = 0;
        uint64_t flags = 0, sideband = 0;
        bool readable = true;
        std::vector<uint8_t> input;
        std::vector<std::pair<uint64_t, size_t>> outputs;
    };
    static constexpr size_t input_limit = 16u << 20, output_limit = 64u << 20;
    Job run_job(const RunRecord& r) {
        Job job;
        job.instance = r.instance; job.flags = r.flags; job.sideband = r.sideband; job.sideband_size = r.sideband_size;
        job.input_size = r.input_size; job.output_size = r.output_size;
        job.input.resize(std::min<size_t>(r.input_size, input_limit));
        job.readable = job.input.empty() || memory_.read(r.input, job.input.data(), job.input.size());
        job.outputs.push_back({r.output, std::min<size_t>(r.output_size, output_limit)});
        return job;
    }
    Job split_job(const SplitRecord& r, const uint8_t* buffers) {
        Job job;
        job.instance = r.instance; job.flags = r.flags; job.sideband = r.sideband; job.sideband_size = r.sideband_size;
        size_t output_total = 0;
        for (size_t i = 0; i < size_t(r.inputs) + r.outputs; ++i) {
            uint64_t address = 0, size = 0;
            std::memcpy(&address, buffers + 16 * i, 8);
            std::memcpy(&size, buffers + 16 * i + 8, 8);
            if (i < r.inputs) {
                const size_t take = size_t(std::min<uint64_t>(size, input_limit - job.input.size()));
                const size_t at = job.input.size();
                job.input.resize(at + take);
                if (take && !memory_.read(address, job.input.data() + at, take)) job.readable = false;
            } else {
                const size_t take = size_t(std::min<uint64_t>(size, output_limit - output_total));
                job.outputs.push_back({address, take});
                output_total += take;
            }
        }
        job.input_size = uint32_t(job.input.size()); job.output_size = uint32_t(output_total);
        return job;
    }
    static size_t output_room(const Job& job) {
        size_t room = 0;
        for (const auto& o : job.outputs) room += o.second;
        return room;
    }
    // The PCM across the job's output buffers, in order.
    bool scatter(const Job& job, const std::vector<uint8_t>& output) {
        size_t at = 0;
        for (const auto& o : job.outputs) {
            if (at == output.size()) break;
            const size_t n = std::min(o.second, output.size() - at);
            if (!memory_.write(o.first, output.data() + at, n)) return false;
            at += n;
        }
        return true;
    }
    // AjmSidebandGaplessDecode: total samples (0: no end), samples to skip at
    // the start, samples skipped.
    struct Gapless { uint32_t total = 0; uint16_t skip = 0, skipped = 0; };
    static_assert(sizeof(Gapless) == 8);
    struct Instance {
        uint32_t codec = 0;
        mp3dec_t decoder;
        uint32_t format = 0, channels = 2, last_channels = 2, last_rate = 48000, last_bitrate = 0;
        uint64_t total = 0; // samples per channel decoded since the last reset
        // AT9: the decoder once initialized with a valid configuration.
        std::unique_ptr<PS4At9Decoder> at9;
        uint8_t at9_config[4] = {};
        bool at9_configured = false, gapless_loop = false;
        uint32_t at9_flags = 0, superframe_left = 0, superframe_frames = 0;
        Gapless gapless_set, gapless; // as set, and what is left of it
        bool gapless_end() const { return gapless_set.total && !gapless.total; }
        void gapless_restart() { gapless.total = gapless_set.total; gapless.skip = gapless_set.skip; gapless.skipped = 0; }
    };
    struct Sideband {
        int32_t result = 0, internal = 0;
        int32_t consumed = 0, written = 0; uint64_t total = 0;
        uint32_t channels = 0, rate = 0, bitrate = 0, format = 0, frames = 0;
        Gapless gapless;
        uint32_t codec_info[4] = {};
    };
    static uint32_t channel_mask(uint32_t channels) {
        switch (channels) {
        case 1: return 0x4;
        case 2: return 0x3;
        case 4: return 0x33;
        case 6: return 0x60f;
        case 8: return 0x63f;
        default: return channels < 32 ? (1u << channels) - 1 : ~0u;
        }
    }
    // The result, then the sections the flags ask for, as far as `size` allows.
    void write_sideband(uint64_t address, uint32_t size, uint64_t flags, const Sideband& s) {
        if (!address) return;
        std::vector<uint8_t> out;
        auto put = [&out](const void* data, size_t bytes) {
            const auto* p = static_cast<const uint8_t*>(data);
            out.insert(out.end(), p, p + bytes);
        };
        const int32_t result[2] = {s.result, s.internal};
        put(result, 8);
        if (flags >> 47 & 1) { // STREAM
            put(&s.consumed, 4); put(&s.written, 4); put(&s.total, 8);
        }
        if (flags >> 46 & 1) { // FORMAT
            const uint32_t format[6] = {s.channels, channel_mask(s.channels), s.rate, s.format, s.bitrate, 0};
            put(format, sizeof format);
        }
        if (flags >> 45 & 1) put(&s.gapless, 8);                                              // GAPLESS_DECODE
        if (flags >> 12 & 1) { const uint32_t mframe[2] = {s.frames, 0}; put(mframe, 8); } // MULTIPLE_FRAMES
        if (flags >> 11 & 1) put(s.codec_info, 16);                                         // GET_CODEC_INFO
        if (out.size() > size) out.resize(size);
        if (!out.empty()) memory_.write(address, out.data(), out.size());
    }
    // RESET: back to the stream's start (AT9: its configuration kept).
    void reset(Instance& in) {
        mp3dec_init(&in.decoder);
        in.total = 0;
        in.gapless_restart();
        if (in.codec == 1 && in.at9_configured) at9_initialize(in, in.at9_config);
    }
    void at9_initialize(Instance& in, const uint8_t config[4]) {
        std::memcpy(in.at9_config, config, 4);
        in.at9_configured = true;
        in.at9 = PS4At9Decoder::create(config);
        in.superframe_left = in.at9 ? in.at9->superframe_bytes : 0;
        in.superframe_frames = 0;
    }
    // A new gapless range, as shadPS4 takes it: a total below the samples
    // already decoded, or a skip below the samples already skipped, is an
    // invalid parameter; a zero field is left as it was unless both are zero.
    int32_t set_gapless(Instance& in, const uint8_t* p) {
        uint32_t total = 0;
        uint16_t skip = 0;
        std::memcpy(&total, p, 4);
        std::memcpy(&skip, p + 4, 2);
        int32_t result = 0;
        const uint32_t decoded = in.gapless_set.total - in.gapless.total;
        if (total != 0 || skip == 0) {
            if (total >= decoded) {
                const int64_t difference = int64_t(in.gapless_set.total) - int64_t(total);
                in.gapless_set.total = total;
                in.gapless.total = uint32_t(int64_t(in.gapless.total) - difference);
            } else result |= result_invalid_parameter;
        }
        const int skipped = int(in.gapless_set.skip) - int(in.gapless.skip);
        if (skip != 0 || total == 0) {
            if (int(skip) >= skipped) {
                const int difference = int(in.gapless_set.skip) - int(skip);
                in.gapless_set.skip = skip;
                in.gapless.skip = uint16_t(int(in.gapless.skip) - difference);
            } else result |= result_invalid_parameter;
        }
        return result;
    }
    // The bytes the next frame writes: what the gapless range leaves of it.
    static size_t at9_next_frame_bytes(const Instance& in) {
        if (!in.at9) return 0;
        const PS4At9Decoder& d = *in.at9;
        const uint32_t skip = std::min<uint32_t>(in.gapless.skip, d.frame_samples);
        uint32_t samples = d.frame_samples - skip;
        if (in.gapless_set.total) samples = std::min(samples, in.gapless.total);
        return size_t(samples) * d.channels * (in.format == 0 ? 2 : 4);
    }
    // The instance's state into the sideband: format, totals, AT9's gapless range and codec info.
    static void describe(const Instance& in, Sideband& s) {
        s.format = in.format;
        s.total = in.total;
        if (in.codec != 1) {
            s.channels = in.last_channels; s.rate = in.last_rate; s.bitrate = in.last_bitrate;
            return;
        }
        s.gapless = in.gapless;
        if (!in.at9) return;
        const PS4At9Decoder& d = *in.at9;
        s.channels = d.channels;
        s.rate = d.rate;
        s.bitrate = uint32_t(uint64_t(d.rate) * d.superframe_bytes * 8 / (uint64_t(d.frames_in_superframe) * d.frame_samples));
        s.codec_info[0] = d.superframe_bytes;
        s.codec_info[1] = d.frames_in_superframe;
        s.codec_info[2] = in.superframe_left; // the bytes the next run needs
        s.codec_info[3] = d.frame_samples;
    }
    void control(const ControlRecord& r) {
        ++controls_;
        Sideband s;
        auto found = instances_.find(r.instance);
        if (found == instances_.end()) {
            s.result = result_not_initialized;
            write_sideband(r.sideband_out, r.sideband_out_size, r.flags, s);
            return;
        }
        Instance& in = *found->second;
        uint8_t params[48] = {};
        size_t have = std::min<size_t>(r.sideband_in_size, sizeof params);
        if (!r.sideband_in || (have && !memory_.read(r.sideband_in, params, have))) have = 0;
        size_t at = 0;
        auto take = [&](size_t bytes) -> const uint8_t* {
            if (at + bytes > have) return nullptr;
            at += bytes;
            return params + at - bytes;
        };
        if (r.flags >> 46 & 1) take(24);                                  // FORMAT
        const uint8_t* gapless = r.flags >> 45 & 1 ? take(8) : nullptr; // GAPLESS_DECODE
        if (r.flags >> 15 & 1) take(8);                                   // RESAMPLE
        const uint8_t* init = r.flags >> 14 & 1 ? take(8) : nullptr;    // INITIALIZE
        if (r.flags >> 13 & 1) reset(in);                                 // RESET
        if (init && in.codec == 1) at9_initialize(in, init);
        if (gapless) s.result |= set_gapless(in, gapless);
        describe(in, s);
        write_sideband(r.sideband_out, r.sideband_out_size, r.flags, s);
    }
    void run(const Job& r) {
        Sideband s;
        ++runs_;
        auto found = instances_.find(r.instance);
        if (found == instances_.end()) { ++unknown_; ++empty_; s.result = result_not_initialized; write_sideband(r.sideband, r.sideband_size, r.flags, s); return; }
        Instance& in = *found->second;
        if (in.codec == 1) { run_at9(r, in); return; }
        const bool multiple = r.flags >> 12 & 1;
        const std::vector<uint8_t>& input = r.input;
        const size_t input_size = input.size(), output_size = output_room(r);
        if (!r.readable) {
            s.result = result_invalid_data; write_sideband(r.sideband, r.sideband_size, r.flags, s); return;
        }
        const size_t sample_bytes = in.format == 0 ? 2 : 4;
        const size_t worst = MINIMP3_MAX_SAMPLES_PER_FRAME * sample_bytes; // both channels of one frame
        std::vector<uint8_t> output;
        output.reserve(std::min(output_size, worst * 16));
        mp3dec_frame_info_t peek{};
        size_t consumed = 0;
        mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
        for (;;) {
            if (consumed >= input_size) { if (!s.frames) s.result |= result_partial_input; break; }
            // Room for this frame as it is (mono, or MPEG-2's 576 samples, need
            // less than the worst case): the header says, without decoding.
            peek = {};
            const int frame_samples = mp3dec_decode_frame(&in.decoder, input.data() + consumed, int(input_size - consumed), nullptr, &peek);
            if (!peek.frame_bytes) { s.result |= result_partial_input; break; } // needs more input
            const size_t frame_bytes_out = size_t(std::max(frame_samples, 0)) * size_t(std::max(peek.channels, 1)) * sample_bytes;
            if (output.size() + std::min(frame_bytes_out, worst) > output_size) { s.result |= result_not_enough_room; break; }
            mp3dec_frame_info_t info{};
            const int samples = mp3dec_decode_frame(&in.decoder, input.data() + consumed, int(input_size - consumed), pcm, &info);
            if (!info.frame_bytes) { s.result |= result_partial_input; break; } // needs more input
            consumed += size_t(info.frame_bytes);
            if (samples <= 0) continue; // tags, junk, or a frame still filling the reservoir
            in.last_channels = uint32_t(info.channels); in.last_rate = uint32_t(info.hz);
            in.last_bitrate = uint32_t(info.bitrate_kbps) * 1000;
            const size_t values = size_t(samples) * size_t(info.channels);
            const size_t at = output.size();
            output.resize(at + values * sample_bytes);
            for (size_t i = 0; i < values; ++i) {
                const int16_t v = pcm[i];
                if (in.format == 0) std::memcpy(&output[at + i * 2], &v, 2);
                else if (in.format == 1) { const int32_t w = int32_t(v) * 65536; std::memcpy(&output[at + i * 4], &w, 4); }
                else { const float f = float(v) / 32768.0f; std::memcpy(&output[at + i * 4], &f, 4); }
            }
            in.total += uint64_t(samples); samples_ += uint64_t(samples);
            ++s.frames;
            if (!multiple) break;
        }
        if (!output.empty() && !scatter(r, output)) s.result |= result_invalid_data;
        // A frame decoded is not a partial input: only "no frame at all" is.
        if (s.frames) s.result &= ~result_partial_input;
        s.consumed = int32_t(consumed); s.written = int32_t(output.size()); s.total = in.total;
        s.channels = in.last_channels; s.rate = in.last_rate; s.bitrate = in.last_bitrate; s.format = in.format;
        write_sideband(r.sideband, r.sideband_size, r.flags, s);
        if (!s.frames) {
            ++empty_;
            if (s.result & result_not_enough_room) ++room_;
            else if (s.result & result_partial_input) ++partial_;
        }
        last_ = {r.input_size, r.output_size, s.frames, s.channels, s.rate, s.format, r.flags, s.result};
    }
    // An AT9 file's RIFF header at input[at]: its fmt chunk's configuration
    // initializes the decoder, its fact chunk sets the gapless range (total
    // samples, encoder delay); `at` moves past the data chunk's header.
    bool at9_riff(Instance& in, const std::vector<uint8_t>& input, size_t& at) {
        static constexpr uint8_t guid[16] = {0xd2, 0x42, 0xe1, 0x47, 0xba, 0x36, 0x8d, 0x4d,
                                             0x88, 0xfc, 0x61, 0x65, 0x4f, 0x8c, 0x83, 0x6c};
        auto word = [&input](size_t p) { uint32_t v; std::memcpy(&v, &input[p], 4); return v; };
        size_t p = at;
        if (input.size() - p < 12 || std::memcmp(&input[p + 8], "WAVE", 4)) return false;
        for (p += 12;;) {
            if (input.size() - p < 8) return false;
            const size_t tag = p, length = word(p + 4);
            p += 8;
            if (!std::memcmp(&input[tag], "data", 4)) { at = p; return true; }
            if (input.size() - p < length) return false;
            if (!std::memcmp(&input[tag], "fmt ", 4)) {
                // WAVEFORMATEXTENSIBLE: tag 0xfffe, the ATRAC9 GUID at 24, configuration at 44.
                if (length < 52 || input[p] != 0xfe || input[p + 1] != 0xff || std::memcmp(&input[p + 24], guid, 16)) return false;
                at9_initialize(in, &input[p + 44]);
            } else if (!std::memcmp(&input[tag], "fact", 4) && length >= 12) {
                in.gapless_set.total = word(p);
                in.gapless_set.skip = uint16_t(word(p + 4));
                in.gapless_restart();
            }
            p += length;
        }
    }
    void run_at9(const Job& r, Instance& in) {
        Sideband s;
        ++runs_; ++at9_runs_;
        const bool multiple = r.flags >> 12 & 1;
        const std::vector<uint8_t>& input = r.input;
        const size_t input_size = input.size(), output_size = output_room(r);
        if (!r.readable) {
            s.result = result_invalid_data; describe(in, s); write_sideband(r.sideband, r.sideband_size, r.flags, s); return;
        }
        const size_t sample_bytes = in.format == 0 ? 2 : 4;
        std::vector<uint8_t> output, frame;
        size_t consumed = 0;
        while (input_size) {
            if (in.gapless_loop && in.gapless_end()) { in.gapless_restart(); in.total = 0; }
            if (!in.gapless_end() && output_size - output.size() < at9_next_frame_bytes(in)) s.result |= result_not_enough_room;
            if (input_size - consumed < in.superframe_left) s.result |= result_partial_input;
            if (s.result) break;
            if ((in.at9_flags & 1) && input_size - consumed >= 4 && !std::memcmp(&input[consumed], "RIFF", 4)) {
                if (!at9_riff(in, input, consumed)) { s.result |= result_invalid_data; break; }
                in.total = 0;
            }
            if (!in.at9) { s.result |= result_not_initialized; break; }
            PS4At9Decoder& d = *in.at9;
            frame.resize(size_t(d.frame_samples) * d.channels * sample_bytes);
            size_t used = 0;
            const uint32_t status = d.decode(input.data() + consumed, input_size - consumed, in.format, in.at9_flags >> 8 & 1, frame.data(), used);
            if (status) {
                s.result |= result_codec_error | result_fatal; s.internal = int32_t(status);
                ++at9_errors_; at9_last_error_ = status;
                break;
            }
            ++s.frames; ++at9_frames_;
            used = std::min(used, input_size - consumed);
            consumed += used;
            in.superframe_left -= uint32_t(std::min<size_t>(used, in.superframe_left));
            // The gapless range: samples skipped at the start, none past the total.
            const uint32_t skip = std::min<uint32_t>(in.gapless.skip, d.frame_samples);
            in.gapless.skip = uint16_t(in.gapless.skip - skip);
            size_t values = size_t(d.frame_samples - skip) * d.channels;
            if (in.gapless_set.total) values = std::min(values, size_t(in.gapless.total) * d.channels);
            values = std::min(values, (output_size - output.size()) / sample_bytes);
            const auto from = frame.begin() + ptrdiff_t(size_t(skip) * d.channels * sample_bytes);
            output.insert(output.end(), from, from + ptrdiff_t(values * sample_bytes));
            const uint32_t samples = uint32_t(values / std::max<uint32_t>(d.channels, 1));
            in.gapless.skipped = uint16_t(in.gapless.skipped + d.frame_samples - samples);
            if (in.gapless_set.total) in.gapless.total -= std::min(samples, in.gapless.total);
            in.total += samples; samples_ += samples;
            // A superframe's last frame: its padding is skipped. The gapless
            // range's end: the rest of the superframe is decoded and dropped.
            ++in.superframe_frames;
            if (in.superframe_frames % d.frames_in_superframe && in.gapless_end()) {
                while (in.superframe_frames % d.frames_in_superframe) {
                    size_t dropped = 0;
                    if (d.decode(input.data() + consumed, input_size - consumed, in.format, false, frame.data(), dropped)) break;
                    dropped = std::min(dropped, input_size - consumed);
                    consumed += dropped;
                    in.superframe_left -= uint32_t(std::min<size_t>(dropped, in.superframe_left));
                    ++s.frames; ++in.superframe_frames;
                }
                in.superframe_frames = 0;
            }
            if (in.superframe_frames % d.frames_in_superframe == 0) {
                consumed += std::min<size_t>(in.superframe_left, input_size - consumed);
                in.superframe_left = d.superframe_bytes;
                in.superframe_frames = 0;
            }
            if (!multiple) break;
        }
        if (!output.empty() && !scatter(r, output)) s.result |= result_invalid_data;
        s.consumed = int32_t(consumed); s.written = int32_t(output.size());
        describe(in, s);
        write_sideband(r.sideband, r.sideband_size, r.flags, s);
        if (!s.frames) {
            ++empty_;
            if (s.result & result_not_enough_room) ++room_;
            else if (s.result & result_partial_input) ++partial_;
        }
        last_ = {r.input_size, r.output_size, s.frames, s.channels, s.rate, s.format, r.flags, s.result};
    }

    PS4GuestMemory& memory_;
    std::mutex lock_;
    std::map<uint32_t, std::unique_ptr<Instance>> instances_;
    uint32_t next_ = 0, batches_ = 0;
    uint64_t jobs_ = 0, samples_ = 0;
    uint64_t runs_ = 0, empty_ = 0, room_ = 0, partial_ = 0, unknown_ = 0, controls_ = 0;
    uint64_t at9_runs_ = 0, at9_frames_ = 0, at9_errors_ = 0;
    uint32_t at9_last_error_ = 0;
    struct Last { uint32_t input_size, output_size, frames, channels, rate, format; uint64_t flags; int32_t result; } last_{};
};

} // namespace maxps4
