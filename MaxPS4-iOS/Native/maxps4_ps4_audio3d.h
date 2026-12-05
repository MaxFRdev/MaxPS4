#pragma once
// libSceAudio3d (shadPS4 libraries/audio3d/audio3d.cpp): up to 4 ports. Each
// mixes, at PortAdvance, one granularity of its bed (2, 6 or 8 channels,
// folded to stereo) and of each object (mono, scaled by its GAIN attribute, 0
// until set) into a queue queue_depth mixes deep; PortPush plays them through
// a stereo AudioOut port of its own once that queue is full, and waits as
// AudioOut does unless asked not to. Positions, spread and the other object
// attributes are accepted, not rendered: objects play centred. AudioOut
// ports opened through Audio3d queue up to queue_depth buffers, played at the
// port's next PortPush or PortFlush.
#include "maxps4_ps4_audio_out.h"

#include <deque>
#include <map>

namespace maxps4 {

class PS4Audio3d final {
public:
    static constexpr int64_t error_invalid_port = int32_t(0x80ea0002u), error_invalid_object = int32_t(0x80ea0003u),
        error_invalid_parameter = int32_t(0x80ea0004u), error_out_of_resources = int32_t(0x80ea0006u),
        error_not_ready = int32_t(0x80ea0007u), error_not_supported = int32_t(0x80ea0008u);
    static constexpr uint32_t port_limit = 4, invalid = 0xffffffffu;
    // OrbisAudio3dBufferMode: no advance, advance without push, advance and push.
    static constexpr uint32_t no_advance = 0, advance_no_push = 1, advance_and_push = 2;
    // Object attributes kept: PCM, GAIN, RESET_STATE.
    static constexpr uint32_t attribute_pcm = 1, attribute_gain = 3, attribute_reset = 9;

    PS4Audio3d(PS4GuestMemory& memory, PS4AudioOut& audio) : memory_(memory), audio_(audio) {}

    int64_t initialize(int64_t reserved) {
        std::lock_guard<std::mutex> lock(lock_);
        if (reserved) return error_invalid_parameter;
        if (initialized_) return error_not_ready;
        initialized_ = true;
        return 0;
    }
    int64_t terminate() {
        std::lock_guard<std::mutex> lock(lock_);
        if (!initialized_) return error_not_ready;
        close_all();
        initialized_ = false;
        return 0;
    }
    void reset() {
        std::lock_guard<std::mutex> lock(lock_);
        close_all();
        initialized_ = false;
    }
    // sceAudio3dGetDefaultOpenParameters: 32 bytes, granularity 256, depth 2, advance and push.
    int64_t default_parameters(uint64_t out) {
        if (!out) return 0;
        const uint32_t p[8] = {0x20, 0, 0x100, 0, 512, 2, advance_and_push, 0};
        return memory_.write(out, p, sizeof p) ? 0 : error_invalid_parameter;
    }
    // PortOpen(user, OrbisAudio3dOpenParameters*, port*): the fields its
    // size_this covers (16, 24, 32 or 40 bytes), checked as shadPS4 does.
    int64_t port_open(int32_t user, uint64_t parameters, uint64_t port_out) {
        if (port_out) write32(port_out, invalid);
        if (user != 0xff || !parameters || !port_out) return error_invalid_parameter;
        uint8_t raw[40] = {};
        uint64_t size = 0;
        if (!memory_.read(parameters, &size, 8)) return error_invalid_parameter;
        size &= ~uint64_t(7);
        if (size < 16 || size > 40 || !memory_.read(parameters, raw, size_t(size))) return error_invalid_parameter;
        Settings s;
        s.granularity = word(raw, 8);
        s.rate = word(raw, 12);
        if (size >= 24) { s.max_objects = word(raw, 16); s.queue_depth = word(raw, 20); s.buffer_mode = advance_no_push; }
        if (size >= 32) s.buffer_mode = word(raw, 24);
        if (size >= 40) s.beds = word(raw, 32);
        return open(s, port_out);
    }
    // PortCreate(granularity, rate, reserved, port*): PortOpen's 16-byte form.
    int64_t port_create(uint32_t granularity, uint32_t rate, int64_t reserved, uint64_t port_out) {
        if (!port_out || reserved) return error_invalid_parameter;
        write32(port_out, invalid);
        Settings s;
        s.granularity = granularity;
        s.rate = rate;
        return open(s, port_out);
    }
    int64_t port_close(uint32_t id) {
        std::lock_guard<std::mutex> lock(lock_);
        auto found = ports_.find(id);
        if (found == ports_.end()) return error_invalid_port;
        close(found->second);
        ports_.erase(found);
        return 0;
    }
    int64_t object_reserve(uint32_t id, uint64_t object_out) {
        if (!object_out) return error_invalid_parameter;
        write32(object_out, invalid);
        std::lock_guard<std::mutex> lock(lock_);
        Port* port = find(id);
        if (!port) return error_invalid_port;
        if (port->objects.size() >= port->settings.max_objects) return error_out_of_resources;
        do ++port->next_object;
        while (port->next_object == 0 || port->next_object == invalid || port->objects.count(port->next_object));
        port->objects[port->next_object] = Object{};
        write32(object_out, port->next_object);
        return 0;
    }
    // An object still playing queued PCM goes once its queue is empty.
    int64_t object_unreserve(uint32_t id, uint32_t object) {
        std::lock_guard<std::mutex> lock(lock_);
        Port* port = find(id);
        if (!port) return error_invalid_port;
        auto found = port->objects.find(object);
        if (found == port->objects.end() || found->second.unreserved) return error_invalid_object;
        if (found->second.pcm.empty()) port->objects.erase(found);
        else found->second.unreserved = true;
        return 0;
    }
    // ObjectSetAttribute(port, object, attribute, value*, size).
    int64_t object_attribute(uint32_t id, uint32_t object, uint32_t attribute, uint64_t value, uint64_t size) {
        std::lock_guard<std::mutex> lock(lock_);
        Port* port = find(id);
        if (!port) return error_invalid_port;
        auto found = port->objects.find(object);
        if (found == port->objects.end()) return 0; // unreserved meanwhile: nothing to do
        if (!size && attribute != attribute_reset) return error_invalid_parameter;
        if (found->second.unreserved) return error_invalid_object;
        if (attribute == attribute_reset) { found->second = Object{}; return 0; }
        return set(*port, found->second, attribute, value, size);
    }
    // ObjectSetAttributes(port, object, count, OrbisAudio3dAttribute*): 24-byte
    // entries (id, value*, size); RESET_STATE first, wherever it is listed.
    int64_t object_attributes(uint32_t id, uint32_t object, uint64_t count, uint64_t array) {
        std::lock_guard<std::mutex> lock(lock_);
        Port* port = find(id);
        if (!port) return error_invalid_port;
        if (!count || !array || count > 4096) return error_invalid_parameter;
        auto found = port->objects.find(object);
        if (found == port->objects.end()) return 0;
        if (found->second.unreserved) return error_invalid_object;
        std::vector<uint8_t> entries(size_t(count) * 24);
        if (!memory_.read(array, entries.data(), entries.size())) return error_invalid_parameter;
        for (size_t i = 0; i < count; ++i)
            if (word(entries.data(), i * 24) == attribute_reset) { found->second = Object{}; break; }
        for (size_t i = 0; i < count; ++i) {
            const uint8_t* e = entries.data() + i * 24;
            const uint32_t attribute = word(e, 0);
            if (attribute == attribute_reset) continue;
            uint64_t value = 0, size = 0;
            std::memcpy(&value, e + 8, 8);
            std::memcpy(&size, e + 16, 8);
            if (attribute == attribute_pcm && size < 24) continue;
            if (const int64_t error = set(*port, found->second, attribute, value, size)) return error;
        }
        return 0;
    }
    // BedWrite(2)(port, channels, format, buffer, frames[, route]): one granularity of the bed.
    int64_t bed_write(uint32_t id, uint32_t channels, uint32_t format, uint64_t buffer, uint32_t frames, uint32_t route) {
        std::lock_guard<std::mutex> lock(lock_);
        Port* port = find(id);
        if (!port) return error_invalid_port;
        if (route > 2 || format > 1 || (channels != 2 && channels != 6 && channels != 8)) return error_invalid_parameter;
        return enqueue(port->bed, *port, format, buffer, frames, channels);
    }
    int64_t advance(uint32_t id) {
        std::lock_guard<std::mutex> lock(lock_);
        Port* port = find(id);
        if (!port) return error_invalid_port;
        if (port->settings.buffer_mode == no_advance) return error_not_supported;
        if (port->mixed.size() >= port->settings.queue_depth) return error_not_ready;
        mix(*port);
        return 0;
    }
    // PortPush(port, blocking): 0 async, 1 sync.
    int64_t push(uint32_t id, uint32_t blocking) {
        int32_t handle = 0;
        size_t chunk = 0;
        {
            std::lock_guard<std::mutex> lock(lock_);
            Port* port = find(id);
            if (!port) return error_invalid_port;
            if (port->settings.buffer_mode != advance_and_push) return error_not_supported;
        }
        if (const int64_t error = drain_linked(id)) return error;
        {
            std::lock_guard<std::mutex> lock(lock_);
            Port* port = find(id);
            if (!port) return error_invalid_port;
            if (const int64_t error = output_port(*port)) return error;
            if (port->mixed.size() < port->settings.queue_depth) return 0;
            handle = port->out; chunk = port->chunk;
        }
        bool played = false;
        if (const int64_t error = play_one(id, handle, chunk, played)) return error;
        if (!played || !blocking) return 0;
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(lock_);
                Port* port = find(id);
                if (!port || port->mixed.size() < port->settings.queue_depth) return 0;
            }
            if (const int64_t error = play_one(id, handle, chunk, played)) return error;
            if (!played) return 0;
        }
    }
    // PortFlush: the linked AudioOut ports' buffers, or every mix queued (one
    // mixed first when none is), played and waited for.
    int64_t flush(uint32_t id) {
        int32_t handle = 0;
        size_t chunk = 0;
        {
            std::lock_guard<std::mutex> lock(lock_);
            Port* port = find(id);
            if (!port) return error_invalid_port;
            if (!port->linked.empty()) {
                handle = -1;
            } else {
                if (port->mixed.empty() && (!port->bed.empty() || any_object_pcm(*port))) mix(*port);
                if (port->mixed.empty()) return 0;
                if (const int64_t error = output_port(*port)) return error;
                handle = port->out; chunk = port->chunk;
            }
        }
        if (handle < 0) {
            if (const int64_t error = drain_linked(id)) return error;
            std::vector<int32_t> handles;
            {
                std::lock_guard<std::mutex> lock(lock_);
                if (Port* port = find(id)) for (const Linked& l : port->linked) handles.push_back(l.handle);
            }
            for (int32_t h : handles) if (const int64_t error = audio_.output(h, 0)) return error;
            return 0;
        }
        for (bool played = true; played;)
            if (const int64_t error = play_one(id, handle, chunk, played)) return error;
        return 0;
    }
    // PortGetQueueLevel(port, level*, available*): mixes queued, room left.
    int64_t queue_level(uint32_t id, uint64_t level_out, uint64_t available_out) {
        std::lock_guard<std::mutex> lock(lock_);
        Port* port = find(id);
        if (!port) return error_invalid_port;
        if (!level_out && !available_out) return error_invalid_parameter;
        const uint32_t level = uint32_t(port->mixed.size()), depth = port->settings.queue_depth;
        if (level_out) write32(level_out, level);
        if (available_out) write32(available_out, level < depth ? depth - level : 0);
        return 0;
    }
    // PortGetAttributesSupported(port, ids*, count*): PCM, GAIN, RESET_STATE.
    int64_t attributes_supported(uint32_t id, uint64_t ids_out, uint64_t count_inout) {
        if (!count_inout) return error_invalid_parameter;
        {
            std::lock_guard<std::mutex> lock(lock_);
            if (!find(id)) return error_invalid_port;
        }
        const uint32_t supported[3] = {attribute_pcm, attribute_gain, attribute_reset};
        uint32_t count = 3;
        if (ids_out) {
            if (!memory_.read(count_inout, &count, 4)) return error_invalid_parameter;
            count = std::min<uint32_t>(count, 3);
            if (count && !memory_.write(ids_out, supported, count * 4)) return error_invalid_parameter;
        }
        write32(count_inout, count);
        return 0;
    }
    // AudioOutOpen(port, user, type, index, length, frequency, param): an
    // AudioOut port whose length is the Audio3d port's granularity.
    int64_t audio_out_open(uint32_t id, int32_t user, int32_t type, int32_t index, uint32_t length, uint32_t frequency, uint32_t param) {
        std::lock_guard<std::mutex> lock(lock_);
        Port* port = find(id);
        if (!port) return error_invalid_port;
        if (length != port->settings.granularity) return error_invalid_parameter;
        const int64_t handle = audio_.open(user, type, index, length, frequency, param, false);
        if (handle < 0) return handle;
        const uint32_t format = param & 0xff;
        port->linked.push_back({int32_t(handle), size_t(length) * PS4AudioOut::channels(format), PS4AudioOut::sample_bytes(format), {}});
        return handle;
    }
    // AudioOutOutput(handle, samples): queued for the next push; the samples queued.
    int64_t audio_out_output(int32_t handle, uint64_t samples) {
        if (!samples) return error_invalid_parameter;
        if (handle < 0 || (handle & 0xffff) > 25) return error_invalid_port;
        std::lock_guard<std::mutex> lock(lock_);
        for (auto& [id, port] : ports_) {
            for (Linked& l : port.linked) {
                if (l.handle != handle) continue;
                if (samples & (l.sample_bytes - 1)) return error_invalid_parameter;
                if (l.pending.size() >= port.settings.queue_depth) return error_not_ready;
                std::vector<uint8_t> buffer(l.values * l.sample_bytes);
                if (!memory_.read(samples, buffer.data(), buffer.size())) return error_invalid_parameter;
                l.pending.push_back(std::move(buffer));
                return int64_t(l.values);
            }
        }
        return error_invalid_port;
    }
    // AudioOutOutputs(OrbisAudioOutOutputParam*, count): 16-byte entries (handle, samples*).
    int64_t audio_out_outputs(uint64_t entries, uint32_t count) {
        if (!entries || !count || count > 64) return error_invalid_parameter;
        for (uint32_t i = 0; i < count; ++i) {
            uint8_t e[16];
            if (!memory_.read(entries + 16 * i, e, sizeof e)) return error_invalid_parameter;
            uint64_t samples = 0;
            std::memcpy(&samples, e + 8, 8);
            const int64_t result = audio_out_output(int32_t(word(e, 0)), samples);
            if (result < 0) return result;
        }
        return 0;
    }
    int64_t audio_out_close(int32_t handle) {
        std::lock_guard<std::mutex> lock(lock_);
        bool found = false;
        for (auto& [id, port] : ports_) {
            const size_t before = port.linked.size();
            port.linked.erase(std::remove_if(port.linked.begin(), port.linked.end(), [handle](const Linked& l) { return l.handle == handle; }),
                              port.linked.end());
            found |= port.linked.size() != before;
        }
        if (!found) return error_invalid_port;
        return audio_.close(handle);
    }
    // For the session report: ports open, mixes made, mixes played.
    struct Stats { uint32_t ports = 0; uint64_t mixes = 0, played = 0, beds = 0, objects = 0; };
    Stats stats() {
        std::lock_guard<std::mutex> lock(lock_);
        Stats s = stats_;
        s.ports = uint32_t(ports_.size());
        return s;
    }

private:
    struct Settings {
        uint32_t granularity = 0, rate = 0, max_objects = 512, queue_depth = 2, buffer_mode = no_advance, beds = 2;
    };
    using Frames = std::vector<float>; // granularity stereo frames
    struct Object {
        std::deque<Frames> pcm;
        float gain = 0.0f;
        bool unreserved = false;
    };
    struct Linked {
        int32_t handle = 0;
        size_t values = 0, sample_bytes = 2; // per buffer
        std::deque<std::vector<uint8_t>> pending;
    };
    struct Port {
        Settings settings;
        int32_t out = 0;   // the AudioOut port pushes play through, once opened
        size_t chunk = 0;  // its length: the granularity, in parts of at most 2048
        std::deque<Frames> bed, mixed;
        std::map<uint32_t, Object> objects;
        uint32_t next_object = 0;
        std::vector<Linked> linked;
    };

    static uint32_t word(const uint8_t* p, size_t at) { uint32_t v; std::memcpy(&v, p + at, 4); return v; }
    void write32(uint64_t address, uint32_t value) { memory_.write(address, &value, 4); }
    Port* find(uint32_t id) {
        auto found = ports_.find(id);
        return found == ports_.end() ? nullptr : &found->second;
    }
    static bool any_object_pcm(const Port& port) {
        for (const auto& [id, object] : port.objects) if (!object.pcm.empty()) return true;
        return false;
    }
    int64_t open(Settings s, uint64_t port_out) {
        std::lock_guard<std::mutex> lock(lock_);
        if (!initialized_) return error_not_ready;
        if (s.rate != 0 || s.granularity < 0x100 || (s.granularity & 0xff) || s.granularity > 0x2000 || !s.max_objects || !s.queue_depth)
            return error_invalid_parameter;
        if ((s.granularity == 0x100 && s.queue_depth > 0x40) || (s.granularity == 0x200 && s.queue_depth > 0x1f) ||
            (s.granularity == 0x300 && s.queue_depth > 0x14) || (s.queue_depth > 0xf && s.granularity > 0x3ff))
            return error_invalid_parameter;
        if (s.buffer_mode > advance_and_push || (s.beds & ~1u) != 2) return error_invalid_parameter;
        s.max_objects = std::min<uint32_t>(s.max_objects, 512);
        for (uint32_t id = 0; id < port_limit; ++id) {
            if (ports_.count(id)) continue;
            ports_[id].settings = s;
            write32(port_out, id);
            return 0;
        }
        return error_out_of_resources;
    }
    void close(Port& port) {
        if (port.out > 0) audio_.close(port.out);
        for (const Linked& l : port.linked) audio_.close(l.handle);
    }
    void close_all() {
        for (auto& [id, port] : ports_) close(port);
        ports_.clear();
    }
    // One granularity of PCM, stereo; short buffers end in silence.
    int64_t enqueue(std::deque<Frames>& queue, const Port& port, uint32_t format, uint64_t buffer, uint32_t frames, uint32_t channels) {
        const size_t bytes = format == 0 ? 2 : 4, granularity = port.settings.granularity;
        if (!buffer || !frames || (buffer & (bytes - 1))) return error_invalid_parameter;
        if (queue.size() >= port.settings.queue_depth) return error_not_ready;
        const size_t count = std::min<size_t>(frames, granularity);
        std::vector<uint8_t> raw(count * channels * bytes);
        if (!memory_.read(buffer, raw.data(), raw.size())) return error_invalid_parameter;
        auto sample = [&](size_t i) {
            if (bytes == 2) { int16_t v; std::memcpy(&v, &raw[2 * i], 2); return float(v) / 32768.0f; }
            float v; std::memcpy(&v, &raw[4 * i], 4);
            return v == v ? v : 0.0f;
        };
        // Front, centre and surrounds at -3 dB; no LFE (shadPS4's fold).
        Frames out(granularity * 2, 0.0f);
        for (size_t f = 0; f < count; ++f) {
            const size_t base = f * channels;
            float left = sample(base), right = channels == 1 ? left : sample(base + 1);
            if (channels >= 6) {
                const float centre = 0.7071f * sample(base + 2);
                left += centre + 0.7071f * sample(base + 4);
                right += centre + 0.7071f * sample(base + 5);
            }
            if (channels == 8) { left += 0.7071f * sample(base + 6); right += 0.7071f * sample(base + 7); }
            out[2 * f] = left; out[2 * f + 1] = right;
        }
        queue.push_back(std::move(out));
        if (&queue == &port.bed) ++stats_.beds; else ++stats_.objects;
        return 0;
    }
    int64_t set(Port& port, Object& object, uint32_t attribute, uint64_t value, uint64_t size) {
        if (attribute == attribute_pcm) {
            // OrbisAudio3dPcm: format (0 S16, else float), samples*, frame count.
            uint8_t pcm[24];
            if (size < 24 || !value || !memory_.read(value, pcm, sizeof pcm)) return error_invalid_parameter;
            uint64_t buffer = 0;
            std::memcpy(&buffer, pcm + 8, 8);
            return enqueue(object.pcm, port, word(pcm, 0) == 0 ? 0 : 1, buffer, word(pcm, 16), 1);
        }
        if (attribute == attribute_gain && size >= 4 && value) {
            float gain = 0.0f;
            if (memory_.read(value, &gain, 4)) object.gain = gain == gain ? gain : 0.0f;
        }
        return 0; // position, spread, priority...: accepted
    }
    void mix(Port& port) {
        Frames out(size_t(port.settings.granularity) * 2, 0.0f);
        auto add = [&out](std::deque<Frames>& queue, float gain) {
            if (queue.empty()) return;
            if (gain != 0.0f)
                for (size_t i = 0; i < out.size(); ++i) out[i] += gain * queue.front()[i];
            queue.pop_front();
        };
        add(port.bed, 1.0f);
        for (auto& [id, object] : port.objects) add(object.pcm, object.gain);
        for (float& v : out) v = std::clamp(v, -1.0f, 1.0f);
        port.mixed.push_back(std::move(out));
        ++stats_.mixes;
        for (auto it = port.objects.begin(); it != port.objects.end();)
            it = it->second.unreserved && it->second.pcm.empty() ? port.objects.erase(it) : std::next(it);
    }
    // The port's own stereo float AudioOut port, opened at the first push.
    int64_t output_port(Port& port) {
        if (port.out > 0) return 0;
        const uint32_t granularity = port.settings.granularity;
        port.chunk = granularity <= 2048 ? granularity : 256;
        const int64_t handle = audio_.open(0xff, 0, 0, uint32_t(port.chunk), PS4AudioOut::rate, 4, false);
        if (handle < 0) return handle;
        port.out = int32_t(handle);
        return 0;
    }
    // The oldest mix, played (and waited for) without the lock.
    int64_t play_one(uint32_t id, int32_t handle, size_t chunk, bool& played) {
        Frames frames;
        {
            std::lock_guard<std::mutex> lock(lock_);
            Port* port = find(id);
            played = port && !port->mixed.empty();
            if (!played) return 0;
            frames = std::move(port->mixed.front());
            port->mixed.pop_front();
            ++stats_.played;
        }
        const size_t total = frames.size() / 2;
        for (size_t at = 0; at < total; at += chunk) {
            const int64_t result = audio_.output_host(handle, reinterpret_cast<const uint8_t*>(frames.data() + 2 * at), chunk * 8);
            if (result < 0) return result;
        }
        return 0;
    }
    // The linked AudioOut ports' queued buffers, played in order.
    int64_t drain_linked(uint32_t id) {
        for (;;) {
            int32_t handle = 0;
            std::vector<uint8_t> buffer;
            {
                std::lock_guard<std::mutex> lock(lock_);
                Port* port = find(id);
                if (!port) return 0;
                auto it = std::find_if(port->linked.begin(), port->linked.end(), [](const Linked& l) { return !l.pending.empty(); });
                if (it == port->linked.end()) return 0;
                handle = it->handle;
                buffer = std::move(it->pending.front());
                it->pending.pop_front();
            }
            const int64_t result = audio_.output_host(handle, buffer.data(), buffer.size());
            if (result < 0) return result;
        }
    }

    PS4GuestMemory& memory_;
    PS4AudioOut& audio_;
    std::mutex lock_;
    bool initialized_ = false;
    std::map<uint32_t, Port> ports_;
    Stats stats_{};
};

} // namespace maxps4
