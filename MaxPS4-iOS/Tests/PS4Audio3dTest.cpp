// libSceAudio3d (maxps4_ps4_audio3d.h): ports open as shadPS4 checks them,
// a bed and a gained object mixed to stereo at PortAdvance, played through
// AudioOut once the queue is full, queue levels, linked AudioOut ports, close.
#include "../Native/maxps4_ps4_audio3d.h"
#include "GuestELFFixture.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>

using namespace maxps4;

static bool near(float a, float b) { return std::fabs(a - b) < 1e-4f; }

int main() {
    GuestELF image;
    auto file = guest_test::elf(40, 2, true);
    guest_test::put(file, 65536, 160, 8);
    assert(image.load(file.data(), file.size(), 6) == 0);
    PS4GuestMemory memory(image);
    PS4Threads threads(memory);
    PS4AudioOut audio(memory, threads);
    PS4Audio3d audio3d(memory, audio);
    const uint64_t params = 0x10000, id_at = 0x10100, pcm = 0x10200, attrs = 0x10300, bed = 0x11000, mono = 0x13000, linked = 0x14000;
    uint32_t id = 0;
    auto read32 = [&](uint64_t at) { uint32_t v = 0; assert(memory.read(at, &v, 4)); return v; };

    assert(audio3d.port_open(0xff, params, id_at) == PS4Audio3d::error_invalid_parameter); // parameters unread: zero size
    assert(audio3d.initialize(1) == PS4Audio3d::error_invalid_parameter);
    assert(audio3d.initialize(0) == 0 && audio3d.initialize(0) == PS4Audio3d::error_not_ready);
    assert(audio3d.default_parameters(params) == 0);
    uint32_t defaults[8] = {};
    assert(memory.read(params, defaults, sizeof defaults));
    assert(defaults[0] == 0x20 && defaults[2] == 256 && defaults[4] == 512 && defaults[5] == 2 && defaults[6] == PS4Audio3d::advance_and_push);
    assert(audio3d.port_open(1, params, id_at) == PS4Audio3d::error_invalid_parameter && read32(id_at) == PS4Audio3d::invalid);
    assert(audio3d.port_open(0xff, params, id_at) == 0 && (id = read32(id_at)) == 0);

    // An object at gain 0.5 playing 0.5 (S16), a stereo float bed (0.25, -0.25).
    assert(audio3d.object_reserve(id, id_at) == 0);
    const uint32_t object = read32(id_at);
    assert(object != 0 && object != PS4Audio3d::invalid);
    const float gain = 0.5f;
    assert(memory.write(pcm, &gain, 4));
    assert(audio3d.object_attribute(id, object, PS4Audio3d::attribute_gain, pcm, 4) == 0);
    std::vector<int16_t> samples(256, 16384);
    assert(memory.write(mono, samples.data(), samples.size() * 2));
    struct { uint32_t format, pad; uint64_t buffer; uint32_t frames, pad2; } block{0, 0, mono, 256, 0};
    assert(memory.write(pcm + 16, &block, sizeof block));
    struct { uint32_t id, pad; uint64_t value, size; } entry{PS4Audio3d::attribute_pcm, 0, pcm + 16, sizeof block};
    assert(memory.write(attrs, &entry, sizeof entry));
    assert(audio3d.object_attributes(id, object, 1, attrs) == 0);
    std::vector<float> stereo(512);
    for (size_t i = 0; i < 256; ++i) { stereo[2 * i] = 0.25f; stereo[2 * i + 1] = -0.25f; }
    assert(memory.write(bed, stereo.data(), stereo.size() * 4));
    assert(audio3d.bed_write(id, 3, 1, bed, 256, 0) == PS4Audio3d::error_invalid_parameter); // 3 channels
    assert(audio3d.bed_write(id, 2, 1, bed + 2, 256, 0) == PS4Audio3d::error_invalid_parameter); // misaligned float
    assert(audio3d.bed_write(id, 2, 1, bed, 256, 0) == 0);

    // Advance mixes one granularity; push waits for a full queue (depth 2).
    assert(audio3d.advance(id) == 0);
    assert(audio3d.queue_level(id, id_at, id_at + 4) == 0 && read32(id_at) == 1 && read32(id_at + 4) == 1);
    assert(audio3d.push(id, 1) == 0);
    std::vector<float> out(1024 * 2);
    assert(audio.read(out.data(), 1024) == 0); // nothing played yet
    assert(audio3d.advance(id) == 0 && audio3d.advance(id) == PS4Audio3d::error_not_ready);
    assert(audio3d.push(id, 1) == 0);
    assert(audio3d.queue_level(id, id_at, 0) == 0 && read32(id_at) == 1);
    assert(audio.read(out.data(), 1024) == 256);
    assert(near(out[0], 0.5f) && near(out[1], 0.0f) && near(out[510], 0.5f) && near(out[511], 0.0f));
    // The second mix (nothing queued) is silence; flush plays it.
    assert(audio3d.flush(id) == 0);
    assert(audio.read(out.data(), 1024) == 256 && out[0] == 0.0f && out[511] == 0.0f);

    // A 5.1 bed: front, then centre and surrounds at -3 dB, no LFE.
    std::vector<int16_t> six(256 * 6, 0);
    for (size_t f = 0; f < 256; ++f) { six[6 * f] = 8192; six[6 * f + 2] = 8192; six[6 * f + 3] = 32767; six[6 * f + 5] = 8192; }
    assert(memory.write(bed, six.data(), six.size() * 2));
    assert(audio3d.bed_write(id, 6, 0, bed, 256, 0) == 0);
    assert(audio3d.flush(id) == 0);
    assert(audio.read(out.data(), 1024) == 256);
    assert(near(out[0], 0.25f + 0.7071f * 0.25f) && near(out[1], 0.7071f * 0.25f + 0.7071f * 0.25f));

    // Attributes supported: the count, then the ids.
    uint32_t count = 8;
    assert(memory.write(id_at, &count, 4));
    assert(audio3d.attributes_supported(id, 0, id_at) == 0 && read32(id_at) == 3);
    assert(audio3d.attributes_supported(id, attrs, id_at) == 0 && read32(attrs) == PS4Audio3d::attribute_pcm && read32(attrs + 8) == PS4Audio3d::attribute_reset);

    // An AudioOut port through Audio3d: its length is the granularity; buffers wait for the push.
    assert(audio3d.audio_out_open(id, 0xff, 0, 0, 512, 48000, 1) == PS4Audio3d::error_invalid_parameter);
    const int64_t handle = audio3d.audio_out_open(id, 0xff, 0, 0, 256, 48000, 1);
    assert(handle > 0);
    std::vector<int16_t> s16(512, 16384);
    assert(memory.write(linked, s16.data(), s16.size() * 2));
    assert(audio3d.audio_out_output(int32_t(handle), linked) == 512);
    assert(audio3d.audio_out_output(int32_t(handle), linked) == 512);
    assert(audio3d.audio_out_output(int32_t(handle), linked) == PS4Audio3d::error_not_ready);
    assert(audio.read(out.data(), 1024) == 0);
    assert(audio3d.push(id, 0) == 0);
    assert(audio.read(out.data(), 1024) == 512 && near(out[0], 0.5f) && near(out[1023], 0.5f));
    assert(audio3d.audio_out_close(int32_t(handle)) == 0 && audio3d.audio_out_close(int32_t(handle)) == PS4Audio3d::error_invalid_port);

    // Unreserve, close; the port is gone.
    assert(audio3d.object_unreserve(id, object) == 0 && audio3d.object_unreserve(id, object) == PS4Audio3d::error_invalid_object);
    assert(audio3d.stats().mixes == 3 && audio3d.stats().ports == 1);
    assert(audio3d.port_close(id) == 0 && audio3d.advance(id) == PS4Audio3d::error_invalid_port);
    assert(audio3d.terminate() == 0 && audio3d.terminate() == PS4Audio3d::error_not_ready);
    // PortCreate: the 16-byte form (no advance, so no push).
    assert(audio3d.initialize(0) == 0 && audio3d.port_create(256, 0, 0, id_at) == 0);
    assert(audio3d.push(read32(id_at), 1) == PS4Audio3d::error_not_supported);
    std::puts("PASS Audio3d: port checks, bed and object mix, queue and push, 5.1 fold, linked AudioOut, close");
}
