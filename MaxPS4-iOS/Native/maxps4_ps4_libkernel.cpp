// libSceAjm's MP3 decoder (maxps4_ps4_ajm.h), compiled here once.
#define MINIMP3_IMPLEMENTATION
#define MINIMP3_NO_SIMD
#include "minimp3.h"
// and its ATRAC9 decoder (LibAtrac9, maxps4_atrac9.h).
#include "maxps4_atrac9.h"
#include "maxps4_ps4_libkernel.h"
#include "maxps4_ps4_http_uri.h"
#include "maxps4_fex_runtime.h"
#include "maxps4_ps4_kernel_path.h"
#include "maxps4_png_decode.h"
#include "maxps4_zlib_inflate.h"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <dirent.h>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <new>
#include <random>
#include <chrono>
#include <thread>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <cstdlib>
#include <unistd.h>
#include <vector>

namespace maxps4 {
namespace {
// PCM out of LibAtrac9's double samples (16-bit scale): S16 as LibAtrac9
// rounds them, S32 at full scale, float in [-1, 1).
class At9Decoder final : public PS4At9Decoder {
public:
    atrac9::Atrac9Handle handle{};
    uint32_t decode(const uint8_t* in, size_t size, uint32_t format, bool planar, uint8_t* out, size_t& used) override {
        atrac9::BitReaderCxt reader;
        atrac9::InitBitReaderCxt(&reader, in, int(std::min<size_t>(size, 1u << 28)));
        const atrac9::At9Status status = atrac9::DecodeFrame(&handle.Frame, &reader);
        if (status != atrac9::ERR_SUCCESS) return uint32_t(status);
        used = size_t(reader.Position / 8);
        const size_t samples = size_t(handle.Config.FrameSamples), count = size_t(handle.Config.ChannelCount);
        for (size_t c = 0; c < count; ++c) {
            const double* pcm = handle.Frame.Channels[c]->Pcm;
            for (size_t i = 0; i < samples; ++i) {
                const size_t index = planar ? c * samples + i : i * count + c;
                const double x = pcm[i] == pcm[i] ? pcm[i] : 0.0;
                if (format == 0) {
                    const int16_t v = int16_t(atrac9::Round(std::clamp(x, -32768.0, 32767.0)));
                    std::memcpy(out + index * 2, &v, 2);
                } else if (format == 1) {
                    const int32_t v = int32_t(std::llround(std::clamp(x * 65536.0, -2147483648.0, 2147483647.0)));
                    std::memcpy(out + index * 4, &v, 4);
                } else {
                    const float v = float(x / 32768.0);
                    std::memcpy(out + index * 4, &v, 4);
                }
            }
        }
        return 0;
    }
};
} // namespace

namespace {
#include "maxps4_ps4_font_data.inc"
std::vector<uint8_t> decode_base64(const char* const* lines, size_t count) {
    std::vector<uint8_t> out;
    uint32_t bits = 0;
    int held = 0;
    for (size_t k = 0; k < count; ++k)
        for (const char* c = lines[k]; *c; ++c) {
            const char* digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            const char* at = std::strchr(digits, *c);
            if (*c == '=' || !at) continue;
            bits = bits << 6 | uint32_t(at - digits);
            held += 6;
            if (held >= 8) { held -= 8; out.push_back(uint8_t(bits >> held)); }
        }
    return out;
}
} // namespace
const std::vector<uint8_t>& builtin_font_data(bool bold) {
    static const std::vector<uint8_t> regular = decode_base64(dejavu_sans, sizeof(dejavu_sans) / sizeof(*dejavu_sans));
    static const std::vector<uint8_t> heavy = decode_base64(dejavu_sans_bold, sizeof(dejavu_sans_bold) / sizeof(*dejavu_sans_bold));
    return bold ? heavy : regular;
}
std::unique_ptr<PS4At9Decoder> PS4At9Decoder::create(const uint8_t config[4]) {
    auto decoder = std::make_unique<At9Decoder>();
    uint8_t bytes[4];
    std::memcpy(bytes, config, 4);
    if (atrac9::InitDecoder(&decoder->handle, bytes, 16) != atrac9::ERR_SUCCESS) return nullptr;
    const atrac9::ConfigData& c = decoder->handle.Config;
    decoder->channels = uint32_t(c.ChannelCount);
    decoder->rate = uint32_t(c.SampleRate);
    decoder->frame_samples = uint32_t(c.FrameSamples);
    decoder->frames_in_superframe = uint32_t(c.FramesPerSuperframe);
    decoder->superframe_bytes = uint32_t(c.SuperframeBytes);
    return decoder;
}
} // namespace maxps4

namespace maxps4::ps4 {
Error host_error(int e) {
    switch (e) {
    case 0: return ok;
    case EPERM: return perm;
    case ENOENT: return noent;
    case EINTR: return intr;
    case EIO: return io;
    case EBADF: return badf;
    case ENOMEM: return nomem;
    case EACCES: return access;
    case EFAULT: return fault;
    case EBUSY: return busy;
    case EEXIST: return exist;
    case EXDEV: return xdev;
    case ENOSPC: return nospc;
    case ENOTEMPTY: return notempty;
    case ENOTDIR: return notdir;
    case EISDIR: return isdir;
    case EINVAL: return inval;
    case EMFILE: case ENFILE: return mfile;
    case EROFS: return rofs;
    case EAGAIN: return again;
    case ELOOP: return loop;
    case ENAMETOOLONG: return nametoolong;
    case ENOSYS: return nosys;
    case EOVERFLOW: return overflow;
    case ENOTSUP: return notsup;
    default: return io; // Never leak a host errno with a different Orbis meaning.
    }
}
}
namespace maxps4 {
using namespace ps4;
namespace {
using Binding = PS4KernelExport;
// scePthreadOnce(once, init) as guest code, since init is guest code. The
// control word (FreeBSD): 0 never done, 1 done, 2 in progress. The first
// caller moves it 0 -> 2, calls init and stores 1; others wait for 1.
// Returns 0. Called with RSP = 8 (mod 16), so PUSH RDI aligns the CALL.
constexpr uint8_t once_code[] = {
    0x8b,0x07, 0x83,0xf8,0x01, 0x74,0x21,      // 00 MOV EAX,[RDI]; CMP EAX,1; JE done
    0x31,0xc0, 0xb9,0x02,0x00,0x00,0x00,       // 07 XOR EAX,EAX; MOV ECX,2
    0xf0,0x0f,0xb1,0x0f, 0x75,0x0d,            // 0e LOCK CMPXCHG [RDI],ECX; JNZ wait
    0x57, 0xff,0xd6, 0x5f,                     // 14 PUSH RDI; CALL RSI; POP RDI
    0xc7,0x07,0x01,0x00,0x00,0x00,             // 18 MOV DWORD [RDI],1
    0x31,0xc0, 0xc3,                           // 1e XOR EAX,EAX; RET
    0xf3,0x90, 0x83,0x3f,0x01, 0x75,0xf9,      // 21 wait: PAUSE; CMP DWORD [RDI],1; JNE wait
    0x31,0xc0, 0xc3};                          // 28 done: XOR EAX,EAX; RET
static_assert(sizeof(once_code) == 0x2b, "pthread_once routine layout");
// libSceLibcInternal's internal_* functions, which the PRX modules games ship
// (Fios2, NpToolkit2...) import: SysV x86-64 routines, string and memory ones
// with REP MOVSB/STOSB, float ones through x87 (FSIN, FPATAN, F2XM1...).
// Assembled from MaxPS4-iOS/Tools/libc-internal-routines.s and checked
// natively against the host libc and libm.
constexpr uint8_t internal_memcpy_code[] = {0x48,0x89,0xf8,0x48,0x89,0xd1,0xf3,0xa4,0xc3};
constexpr uint8_t internal_memmove_code[] = {0x48,0x89,0xf8,0x48,0x89,0xd1,0x48,0x39,0xf7,0x76,0x18,0x4c,0x8d,0x04,0x16,0x4c,0x39,0xc7,0x73,0x0f,0x48,0x8d,0x74,0x16,0xff,0x48,0x8d,0x7c,0x17,0xff,0xfd,0xf3,0xa4,0xfc,0xc3,0xf3,0xa4,0xc3};
constexpr uint8_t internal_memset_code[] = {0x49,0x89,0xf9,0x89,0xf0,0x48,0x89,0xd1,0xf3,0xaa,0x4c,0x89,0xc8,0xc3};
constexpr uint8_t internal_memcmp_code[] = {0x31,0xc0,0x48,0x85,0xd2,0x74,0x15,0x0f,0xb6,0x07,0x0f,0xb6,0x0e,0x29,0xc8,0x75,0x0b,0x48,0xff,0xc7,0x48,0xff,0xc6,0x48,0xff,0xca,0xeb,0xe6,0xc3};
constexpr uint8_t internal_strlen_code[] = {0x48,0x89,0xf8,0x80,0x38,0x00,0x74,0x05,0x48,0xff,0xc0,0xeb,0xf6,0x48,0x29,0xf8,0xc3};
constexpr uint8_t internal_strcmp_code[] = {0x0f,0xb6,0x07,0x0f,0xb6,0x0e,0x29,0xc8,0x75,0x0c,0x85,0xc9,0x74,0x08,0x48,0xff,0xc7,0x48,0xff,0xc6,0xeb,0xea,0xc3};
constexpr uint8_t internal_strncmp_code[] = {0x31,0xc0,0x48,0x85,0xd2,0x74,0x19,0x0f,0xb6,0x07,0x0f,0xb6,0x0e,0x29,0xc8,0x75,0x0f,0x85,0xc9,0x74,0x0b,0x48,0xff,0xc7,0x48,0xff,0xc6,0x48,0xff,0xca,0xeb,0xe2,0xc3};
constexpr uint8_t internal_strncpy_code[] = {0x48,0x89,0xf8,0x48,0x85,0xd2,0x74,0x24,0x0f,0xb6,0x0e,0x88,0x0f,0x48,0xff,0xc7,0x48,0xff,0xca,0x85,0xc9,0x74,0x05,0x48,0xff,0xc6,0xeb,0xe7,0x48,0x85,0xd2,0x74,0x0b,0xc6,0x07,0x00,0x48,0xff,0xc7,0x48,0xff,0xca,0xeb,0xf0,0xc3};
constexpr uint8_t internal_memcpy_s_code[] = {0x48,0x85,0xff,0x74,0x2c,0x48,0x85,0xd2,0x74,0x20,0x48,0x39,0xf1,0x77,0x0e,0x48,0x87,0xd6,0x48,0x89,0xc8,0x48,0x89,0xc1,0xf3,0xa4,0x31,0xc0,0xc3,0x48,0x89,0xf1,0x31,0xc0,0xf3,0xaa,0xb8,0x22,0x00,0x00,0x00,0xc3,0x48,0x89,0xf1,0x31,0xc0,0xf3,0xaa,0xb8,0x16,0x00,0x00,0x00,0xc3};
constexpr uint8_t internal_strncpy_s_code[] = {0x48,0x85,0xff,0x74,0x42,0x48,0x85,0xf6,0x74,0x3d,0x48,0x85,0xd2,0x74,0x35,0x49,0x89,0xf8,0x48,0x85,0xc9,0x74,0x1d,0x0f,0xb6,0x02,0x85,0xc0,0x74,0x16,0x48,0x83,0xfe,0x01,0x76,0x16,0x88,0x07,0x48,0xff,0xc7,0x48,0xff,0xc2,0x48,0xff,0xce,0x48,0xff,0xc9,0xeb,0xde,0xc6,0x07,0x00,0x31,0xc0,0xc3,0x41,0xc6,0x00,0x00,0xb8,0x22,0x00,0x00,0x00,0xc3,0xc6,0x07,0x00,0xb8,0x16,0x00,0x00,0x00,0xc3};
constexpr uint8_t internal_sinf_code[] = {0x48,0x83,0xec,0x08,0xf3,0x0f,0x11,0x04,0x24,0xd9,0x04,0x24,0xd9,0xfe,0xd9,0x1c,0x24,0xf3,0x0f,0x10,0x04,0x24,0x48,0x83,0xc4,0x08,0xc3};
constexpr uint8_t internal_cosf_code[] = {0x48,0x83,0xec,0x08,0xf3,0x0f,0x11,0x04,0x24,0xd9,0x04,0x24,0xd9,0xff,0xd9,0x1c,0x24,0xf3,0x0f,0x10,0x04,0x24,0x48,0x83,0xc4,0x08,0xc3};
constexpr uint8_t internal_tanf_code[] = {0x48,0x83,0xec,0x08,0xf3,0x0f,0x11,0x04,0x24,0xd9,0x04,0x24,0xd9,0xf2,0xdd,0xd8,0xd9,0x1c,0x24,0xf3,0x0f,0x10,0x04,0x24,0x48,0x83,0xc4,0x08,0xc3};
constexpr uint8_t internal_atanf_code[] = {0x48,0x83,0xec,0x08,0xf3,0x0f,0x11,0x04,0x24,0xd9,0x04,0x24,0xd9,0xe8,0xd9,0xf3,0xd9,0x1c,0x24,0xf3,0x0f,0x10,0x04,0x24,0x48,0x83,0xc4,0x08,0xc3};
constexpr uint8_t internal_atan2f_code[] = {0x48,0x83,0xec,0x08,0xf3,0x0f,0x11,0x04,0x24,0xd9,0x04,0x24,0xf3,0x0f,0x11,0x0c,0x24,0xd9,0x04,0x24,0xd9,0xf3,0xd9,0x1c,0x24,0xf3,0x0f,0x10,0x04,0x24,0x48,0x83,0xc4,0x08,0xc3};
constexpr uint8_t internal_expf_code[] = {0x48,0x83,0xec,0x08,0xf3,0x0f,0x11,0x04,0x24,0xd9,0x04,0x24,0xd9,0xea,0xde,0xc9,0xd9,0xc0,0xd9,0xfc,0xdc,0xe9,0xd9,0xc9,0xd9,0xf0,0xd9,0xe8,0xde,0xc1,0xd9,0xfd,0xdd,0xd9,0xd9,0x1c,0x24,0xf3,0x0f,0x10,0x04,0x24,0x48,0x83,0xc4,0x08,0xc3};
constexpr uint8_t internal_logf_code[] = {0x48,0x83,0xec,0x08,0xf3,0x0f,0x11,0x04,0x24,0xd9,0xed,0xd9,0x04,0x24,0xd9,0xf1,0xd9,0x1c,0x24,0xf3,0x0f,0x10,0x04,0x24,0x48,0x83,0xc4,0x08,0xc3};
constexpr uint8_t internal_sincosf_code[] = {0x48,0x83,0xec,0x08,0xf3,0x0f,0x11,0x04,0x24,0xd9,0x04,0x24,0xd9,0xfb,0xd9,0x1e,0xd9,0x1f,0x48,0x83,0xc4,0x08,0xc3};
constexpr uint8_t internal_atan_code[] = {0x48,0x83,0xec,0x08,0xf2,0x0f,0x11,0x04,0x24,0xdd,0x04,0x24,0xd9,0xe8,0xd9,0xf3,0xdd,0x1c,0x24,0xf2,0x0f,0x10,0x04,0x24,0x48,0x83,0xc4,0x08,0xc3};
constexpr uint8_t internal_cos_code[] = {0x48,0x83,0xec,0x08,0xf2,0x0f,0x11,0x04,0x24,0xdd,0x04,0x24,0xd9,0xff,0xdd,0x1c,0x24,0xf2,0x0f,0x10,0x04,0x24,0x48,0x83,0xc4,0x08,0xc3};
constexpr uint8_t internal_tan_code[] = {0x48,0x83,0xec,0x08,0xf2,0x0f,0x11,0x04,0x24,0xdd,0x04,0x24,0xd9,0xf2,0xdd,0xd8,0xdd,0x1c,0x24,0xf2,0x0f,0x10,0x04,0x24,0x48,0x83,0xc4,0x08,0xc3};
// libm functions the game imports from libSceLibcInternal, compiled from
// x87 cores with no data, calls or relocations (SysV: xmm0/xmm1 in, xmm0
// out; sincos stores through rdi/rsi), checked against glibc's libm.
constexpr uint8_t internal_sin_code[] = {0xf2,0x0f,0x11,0x44,0x24,0xf0,0xdd,0x44,0x24,0xf0,0xd9,0xfe,0xdd,0x5c,0x24,0xf0,0xf2,0x0f,0x10,0x44,0x24,0xf0,0xc3};
constexpr uint8_t internal_exp_code[] = {0x66,0x0f,0x2e,0xc0,0x7a,0x40,0x66,0x48,0x0f,0x7e,0xc0,0x48,0xba,0x00,0x00,0x00,0x00,0x00,0x00,0xe0,0xff,0x48,0x8d,0x0c,0x00,0x48,0x39,0xd1,0x74,0x32,0xf2,0x0f,0x11,0x44,0x24,0xf0,0xd9,0xea,0xdc,0x4c,0x24,0xf0,0xd9,0xc0,0xd9,0xfc,0xdc,0xe9,0xd9,0xc9,0xd9,0xf0,0xd9,0xe8,0xde,0xc1,0xd9,0xfd,0xdd,0xd9,0xdd,0x5c,0x24,0xf0,0xf2,0x0f,0x10,0x44,0x24,0xf0,0xc3,0x66,0x0f,0x1f,0x84,0x00,0x00,0x00,0x00,0x00,0x48,0x85,0xc0,0x79,0xf1,0x31,0xc0,0x66,0x48,0x0f,0x6e,0xc0,0xc3};
constexpr uint8_t internal_exp2_code[] = {0x66,0x0f,0x2e,0xc0,0x7a,0x3e,0x66,0x48,0x0f,0x7e,0xc0,0x48,0xba,0x00,0x00,0x00,0x00,0x00,0x00,0xe0,0xff,0x48,0x8d,0x0c,0x00,0x48,0x39,0xd1,0x74,0x2a,0xf2,0x0f,0x11,0x44,0x24,0xf0,0xdd,0x44,0x24,0xf0,0xd9,0xc0,0xd9,0xfc,0xdc,0xe9,0xd9,0xc9,0xd9,0xf0,0xd9,0xe8,0xde,0xc1,0xd9,0xfd,0xdd,0xd9,0xdd,0x5c,0x24,0xf0,0xf2,0x0f,0x10,0x44,0x24,0xf0,0xc3,0x0f,0x1f,0x00,0x48,0x85,0xc0,0x79,0xf7,0x31,0xc0,0x66,0x48,0x0f,0x6e,0xc0,0xc3};
constexpr uint8_t internal_log_code[] = {0xf2,0x0f,0x11,0x44,0x24,0xf0,0xdd,0x44,0x24,0xf0,0xd9,0xed,0xd9,0xc9,0xd9,0xf1,0xdd,0x5c,0x24,0xf0,0xf2,0x0f,0x10,0x44,0x24,0xf0,0xc3};
constexpr uint8_t internal_log10_code[] = {0xf2,0x0f,0x11,0x44,0x24,0xf0,0xdd,0x44,0x24,0xf0,0xd9,0xec,0xd9,0xc9,0xd9,0xf1,0xdd,0x5c,0x24,0xf0,0xf2,0x0f,0x10,0x44,0x24,0xf0,0xc3};
constexpr uint8_t internal_atan2_code[] = {0xf2,0x0f,0x11,0x44,0x24,0xe8,0xf2,0x0f,0x11,0x4c,0x24,0xf0,0xdd,0x44,0x24,0xe8,0xdd,0x44,0x24,0xf0,0xd9,0xf3,0xdd,0x5c,0x24,0xe8,0xf2,0x0f,0x10,0x44,0x24,0xe8,0xc3};
constexpr uint8_t internal_asin_code[] = {0xf2,0x0f,0x11,0x44,0x24,0xf0,0xdd,0x44,0x24,0xf0,0xd9,0xc0,0xd9,0xe8,0xd9,0xca,0xd8,0xc8,0xde,0xea,0xd9,0xc9,0xd9,0xfa,0xd9,0xf3,0xdd,0x5c,0x24,0xf0,0xf2,0x0f,0x10,0x44,0x24,0xf0,0xc3};
constexpr uint8_t internal_acos_code[] = {0xf2,0x0f,0x11,0x44,0x24,0xf0,0xdd,0x44,0x24,0xf0,0xd9,0xc0,0xd9,0xe8,0xd9,0xca,0xd8,0xc8,0xde,0xea,0xd9,0xc9,0xd9,0xfa,0xd9,0xc9,0xd9,0xf3,0xdd,0x5c,0x24,0xf0,0xf2,0x0f,0x10,0x44,0x24,0xf0,0xc3};
constexpr uint8_t internal_sincos_code[] = {0xf2,0x0f,0x11,0x44,0x24,0xf0,0xdd,0x44,0x24,0xf0,0xd9,0xfb,0xd9,0xc9,0xdd,0x1f,0xdd,0x1e,0xc3};
constexpr uint8_t internal_pow_code[] = {0x66,0x48,0x0f,0x7e,0xca,0x48,0x89,0xd7,0x66,0x48,0x0f,0x7e,0xc0,0x48,0x01,0xff,0x74,0x7e,0x48,0xb9,0x00,0x00,0x00,0x00,0x00,0x00,0xf0,0x3f,0x66,0x0f,0x28,0xd0,0x48,0x39,0xc8,0x74,0x0e,0x66,0x0f,0x2e,0xc0,0x7b,0x15,0x66,0x0f,0x28,0xd0,0xf2,0x0f,0x58,0xd1,0x66,0x0f,0x28,0xc2,0xc3,0x0f,0x1f,0x84,0x00,0x00,0x00,0x00,0x00,0x66,0x0f,0x2e,0xc9,0x7a,0xe5,0x48,0x89,0xd7,0x48,0xc1,0xef,0x34,0x81,0xe7,0xff,0x07,0x00,0x00,0x81,0xff,0x33,0x04,0x00,0x00,0x7e,0x4d,0x31,0xc9,0x41,0xba,0x01,0x00,0x00,0x00,0x48,0x89,0xc6,0x49,0x89,0xc3,0x48,0xc1,0xee,0x3f,0x4d,0x01,0xdb,0x0f,0x85,0x92,0x00,0x00,0x00,0x21,0xf1,0x48,0x85,0xd2,0x0f,0x88,0x37,0x01,0x00,0x00,0x48,0xc1,0xe1,0x3f,0x66,0x48,0x0f,0x6e,0xd1,0x66,0x0f,0x28,0xc2,0xc3,0x90,0xd9,0xe8,0xdd,0x5c,0x24,0xf0,0xf2,0x0f,0x10,0x54,0x24,0xf0,0x66,0x0f,0x28,0xc2,0xc3,0x0f,0x1f,0x80,0x00,0x00,0x00,0x00,0x81,0xff,0xfe,0x03,0x00,0x00,0x7e,0x40,0xb9,0x33,0x04,0x00,0x00,0x49,0xc7,0xc0,0xff,0xff,0xff,0xff,0x48,0xbe,0xff,0xff,0xff,0xff,0xff,0xff,0x0f,0x00,0x29,0xf9,0x48,0x21,0xd6,0x49,0xd3,0xe0,0x48,0x0f,0xba,0xee,0x34,0x49,0xf7,0xd0,0x49,0x85,0xf0,0x75,0x15,0x48,0xd3,0xee,0x41,0xba,0x01,0x00,0x00,0x00,0x48,0x89,0xf1,0x83,0xe1,0x01,0xe9,0x74,0xff,0xff,0xff,0x90,0x48,0x89,0xc6,0x49,0x89,0xc3,0x31,0xc9,0x45,0x31,0xd2,0x48,0xc1,0xee,0x3f,0x4d,0x01,0xdb,0x0f,0x84,0x6e,0xff,0xff,0xff,0x49,0xb8,0x00,0x00,0x00,0x00,0x00,0x00,0xf0,0x7f,0x49,0x89,0xc1,0x4d,0x21,0xc1,0x4d,0x39,0xc1,0x0f,0x84,0xdf,0x00,0x00,0x00,0x48,0x0f,0xba,0xf0,0x3f,0x66,0x48,0x0f,0x6e,0xd8,0xf2,0x0f,0x11,0x5c,0x24,0xf0,0x81,0xff,0xff,0x07,0x00,0x00,0x0f,0x84,0xa3,0x00,0x00,0x00,0x83,0xe6,0x01,0x45,0x85,0xd2,0x75,0x1b,0x40,0x84,0xf6,0x74,0x16,0x48,0xb8,0x00,0x00,0x00,0x00,0x00,0x00,0xf8,0x7f,0x66,0x48,0x0f,0x6e,0xd0,0xe9,0xd5,0xfe,0xff,0xff,0x66,0x90,0xdd,0x44,0x24,0xf0,0xf2,0x0f,0x11,0x4c,0x24,0xf0,0xd9,0xe8,0xd9,0xc9,0xd9,0xf1,0xdc,0x4c,0x24,0xf0,0xd9,0xc0,0xd9,0xfc,0xdc,0xe9,0xd9,0xc9,0xd9,0xf0,0xd9,0xe8,0xde,0xc1,0xd9,0xfd,0xdd,0xd9,0xdd,0x5c,0x24,0xf0,0xf2,0x0f,0x10,0x54,0x24,0xf0,0x85,0xc9,0x0f,0x84,0x9b,0xfe,0xff,0xff,0x40,0x84,0xf6,0x0f,0x84,0x92,0xfe,0xff,0xff,0x66,0x48,0x0f,0x7e,0xd0,0x48,0x0f,0xba,0xf8,0x3f,0x66,0x48,0x0f,0x6e,0xd0,0xe9,0x7e,0xfe,0xff,0xff,0x0f,0x1f,0x00,0x48,0xb8,0x00,0x00,0x00,0x00,0x00,0x00,0xf0,0x7f,0x85,0xc9,0x48,0xba,0x00,0x00,0x00,0x00,0x00,0x00,0xf0,0xff,0x48,0x0f,0x45,0xc2,0x66,0x48,0x0f,0x6e,0xd0,0xe9,0x57,0xfe,0xff,0xff,0x0f,0x1f,0x40,0x00,0xdd,0x44,0x24,0xf0,0xd9,0xe8,0xd9,0xc9,0xdb,0xe9,0x7a,0x34,0x75,0x32,0xdd,0xd8,0xdd,0x5c,0x24,0xf0,0xf2,0x0f,0x10,0x54,0x24,0xf0,0xe9,0x34,0xfe,0xff,0xff,0x90,0x48,0x21,0xce,0x48,0xc1,0xe6,0x3f,0x49,0x09,0xf1,0x48,0x85,0xd2,0x49,0x0f,0x49,0xf1,0x66,0x48,0x0f,0x6e,0xd6,0xe9,0x18,0xfe,0xff,0xff,0x0f,0x1f,0x44,0x00,0x00,0x31,0xc0,0xdf,0xf1,0xdd,0xd8,0x0f,0x97,0xc0,0x48,0xc1,0xea,0x3f,0x39,0xd0,0xb8,0x00,0x00,0x00,0x00,0x48,0xba,0x00,0x00,0x00,0x00,0x00,0x00,0xf0,0x7f,0x48,0x0f,0x45,0xc2,0x66,0x48,0x0f,0x6e,0xd0,0xe9,0xe7,0xfd,0xff,0xff,0xc3}; // ends with a jump back: a ret closes it (never reached)
constexpr uint8_t internal_acosf_code[] = {0xf3,0x0f,0x11,0x44,0x24,0xf0,0xd9,0x44,0x24,0xf0,0x66,0x0f,0xef,0xc0,0xd9,0xc0,0xd9,0xe8,0xd9,0xca,0xd8,0xc8,0xde,0xea,0xd9,0xc9,0xd9,0xfa,0xd9,0xc9,0xd9,0xf3,0xdd,0x5c,0x24,0xf0,0xf2,0x0f,0x5a,0x44,0x24,0xf0,0xc3};
constexpr uint8_t internal_asinf_code[] = {0xf3,0x0f,0x11,0x44,0x24,0xf0,0xd9,0x44,0x24,0xf0,0x66,0x0f,0xef,0xc0,0xd9,0xc0,0xd9,0xe8,0xd9,0xca,0xd8,0xc8,0xde,0xea,0xd9,0xc9,0xd9,0xfa,0xd9,0xf3,0xdd,0x5c,0x24,0xf0,0xf2,0x0f,0x5a,0x44,0x24,0xf0,0xc3};
constexpr uint8_t internal_exp2f_code[] = {0x0f,0x2e,0xc0,0x7a,0x4a,0x48,0xba,0x00,0x00,0x00,0x00,0x00,0x00,0xe0,0xff,0x66,0x0f,0xef,0xc9,0xf3,0x0f,0x5a,0xc8,0x66,0x48,0x0f,0x7e,0xc8,0x48,0x8d,0x0c,0x00,0x48,0x39,0xd1,0x74,0x2b,0xf3,0x0f,0x11,0x44,0x24,0xf0,0x66,0x0f,0xef,0xc0,0xd9,0x44,0x24,0xf0,0xd9,0xc0,0xd9,0xfc,0xdc,0xe9,0xd9,0xc9,0xd9,0xf0,0xd9,0xe8,0xde,0xc1,0xd9,0xfd,0xdd,0xd9,0xdd,0x5c,0x24,0xf0,0xf2,0x0f,0x5a,0x44,0x24,0xf0,0xc3,0x48,0x85,0xc0,0x79,0xfa,0x31,0xc0,0x66,0x48,0x0f,0x6e,0xc0,0xf2,0x0f,0x5a,0xc0,0xc3};
constexpr uint8_t internal_log10f_code[] = {0xf3,0x0f,0x11,0x44,0x24,0xf0,0x66,0x0f,0xef,0xc0,0xd9,0x44,0x24,0xf0,0xd9,0xec,0xd9,0xc9,0xd9,0xf1,0xdd,0x5c,0x24,0xf0,0xf2,0x0f,0x5a,0x44,0x24,0xf0,0xc3};
constexpr uint8_t internal_powf_code[] = {0x66,0x0f,0xef,0xd2,0xf3,0x0f,0x5a,0xd0,0x66,0x48,0x0f,0x7e,0xd0,0x66,0x0f,0xef,0xd2,0xf3,0x0f,0x5a,0xd1,0x66,0x48,0x0f,0x7e,0xd2,0x48,0x89,0xd7,0x48,0x01,0xff,0x74,0x7e,0x48,0xb9,0x00,0x00,0x00,0x00,0x00,0x00,0xf0,0x3f,0x0f,0x28,0xd0,0x48,0x39,0xc8,0x74,0x0c,0x0f,0x2e,0xc0,0x7b,0x0f,0xf3,0x0f,0x58,0xc8,0x0f,0x28,0xd1,0x0f,0x28,0xc2,0xc3,0x0f,0x1f,0x40,0x00,0x0f,0x2e,0xc9,0x7a,0xec,0x48,0x89,0xd7,0x48,0xc1,0xef,0x34,0x81,0xe7,0xff,0x07,0x00,0x00,0x81,0xff,0x33,0x04,0x00,0x00,0x7e,0x56,0x31,0xc9,0x41,0xba,0x01,0x00,0x00,0x00,0x48,0x89,0xc6,0x49,0x89,0xc3,0x48,0xc1,0xee,0x3f,0x4d,0x01,0xdb,0x0f,0x85,0x9b,0x00,0x00,0x00,0x21,0xf1,0x48,0x85,0xd2,0x0f,0x88,0x48,0x01,0x00,0x00,0x48,0xc1,0xe1,0x3f,0x66,0x48,0x0f,0x6e,0xd1,0xf2,0x0f,0x5a,0xd2,0x0f,0x28,0xc2,0xc3,0x0f,0x1f,0x80,0x00,0x00,0x00,0x00,0xd9,0xe8,0x66,0x0f,0xef,0xd2,0xdd,0x5c,0x24,0xf0,0xf2,0x0f,0x5a,0x54,0x24,0xf0,0x0f,0x28,0xc2,0xc3,0x0f,0x1f,0x40,0x00,0x81,0xff,0xfe,0x03,0x00,0x00,0x7e,0x40,0xb9,0x33,0x04,0x00,0x00,0x49,0xc7,0xc0,0xff,0xff,0xff,0xff,0x48,0xbe,0xff,0xff,0xff,0xff,0xff,0xff,0x0f,0x00,0x29,0xf9,0x48,0x21,0xd6,0x49,0xd3,0xe0,0x48,0x0f,0xba,0xee,0x34,0x49,0xf7,0xd0,0x49,0x85,0xf0,0x75,0x15,0x48,0xd3,0xee,0x41,0xba,0x01,0x00,0x00,0x00,0x48,0x89,0xf1,0x83,0xe1,0x01,0xe9,0x6b,0xff,0xff,0xff,0x90,0x48,0x89,0xc6,0x49,0x89,0xc3,0x31,0xc9,0x45,0x31,0xd2,0x48,0xc1,0xee,0x3f,0x4d,0x01,0xdb,0x0f,0x84,0x65,0xff,0xff,0xff,0x49,0xb8,0x00,0x00,0x00,0x00,0x00,0x00,0xf0,0x7f,0x49,0x89,0xc1,0x4d,0x21,0xc1,0x4d,0x39,0xc1,0x0f,0x84,0x07,0x01,0x00,0x00,0x48,0x0f,0xba,0xf0,0x3f,0x66,0x48,0x0f,0x6e,0xd8,0xf2,0x0f,0x11,0x5c,0x24,0xf0,0x81,0xff,0xff,0x07,0x00,0x00,0x0f,0x84,0xc3,0x00,0x00,0x00,0x83,0xe6,0x01,0x45,0x85,0xd2,0x75,0x23,0x40,0x84,0xf6,0x74,0x1e,0x48,0xb8,0x00,0x00,0x00,0x00,0x00,0x00,0xf8,0x7f,0x66,0x48,0x0f,0x6e,0xd0,0xf2,0x0f,0x5a,0xd2,0xe9,0xce,0xfe,0xff,0xff,0x66,0x0f,0x1f,0x44,0x00,0x00,0xdd,0x44,0x24,0xf0,0xf3,0x0f,0x11,0x4c,0x24,0xf0,0xd9,0xe8,0xd9,0xc9,0xd9,0xf1,0xd8,0x4c,0x24,0xf0,0xd9,0xc0,0xd9,0xfc,0xdc,0xe9,0xd9,0xc9,0xd9,0xf0,0xd9,0xe8,0xde,0xc1,0xd9,0xfd,0xdd,0xd9,0xdd,0x5c,0x24,0xf0,0x85,0xc9,0x74,0x5a,0x40,0x84,0xf6,0x74,0x55,0xf2,0x0f,0x10,0x64,0x24,0xf0,0x66,0x48,0x0f,0x7e,0xe0,0x48,0x0f,0xba,0xf8,0x3f,0x66,0x48,0x0f,0x6e,0xd0,0xf2,0x0f,0x5a,0xd2,0xe9,0x77,0xfe,0xff,0xff,0x0f,0x1f,0x80,0x00,0x00,0x00,0x00,0x48,0xb8,0x00,0x00,0x00,0x00,0x00,0x00,0xf0,0x7f,0x85,0xc9,0x48,0xba,0x00,0x00,0x00,0x00,0x00,0x00,0xf0,0xff,0x48,0x0f,0x45,0xc2,0x66,0x48,0x0f,0x6e,0xd0,0xf2,0x0f,0x5a,0xd2,0xe9,0x48,0xfe,0xff,0xff,0x0f,0x1f,0x84,0x00,0x00,0x00,0x00,0x00,0x66,0x0f,0xef,0xd2,0xf2,0x0f,0x5a,0x54,0x24,0xf0,0xe9,0x31,0xfe,0xff,0xff,0x90,0xdd,0x44,0x24,0xf0,0xd9,0xe8,0xd9,0xc9,0xdb,0xe9,0x7a,0x44,0x75,0x42,0xdd,0xd8,0xdd,0x5c,0x24,0xf0,0x66,0x0f,0xef,0xd2,0xf2,0x0f,0x5a,0x54,0x24,0xf0,0xe9,0x0d,0xfe,0xff,0xff,0x0f,0x1f,0x44,0x00,0x00,0x48,0x21,0xce,0x48,0xc1,0xe6,0x3f,0x49,0x09,0xf1,0x48,0x85,0xd2,0x49,0x0f,0x49,0xf1,0x66,0x48,0x0f,0x6e,0xd6,0xf2,0x0f,0x5a,0xd2,0xe9,0xe9,0xfd,0xff,0xff,0x66,0x0f,0x1f,0x84,0x00,0x00,0x00,0x00,0x00,0x31,0xc0,0xdf,0xf1,0xdd,0xd8,0x0f,0x97,0xc0,0x48,0xc1,0xea,0x3f,0x39,0xd0,0xb8,0x00,0x00,0x00,0x00,0x48,0xba,0x00,0x00,0x00,0x00,0x00,0x00,0xf0,0x7f,0x48,0x0f,0x45,0xc2,0x66,0x48,0x0f,0x6e,0xd0,0xf2,0x0f,0x5a,0xd2,0xe9,0xb0,0xfd,0xff,0xff,0xc3}; // ends with a jump back: a ret closes it (never reached)
// String routines, compiled the same way (strcpy_s: 0, EINVAL 22 or ERANGE 34).
constexpr uint8_t internal_strcat_code[] = {0x80,0x3f,0x00,0x48,0x89,0xf8,0x48,0x89,0xf9,0x74,0x0e,0x0f,0x1f,0x44,0x00,0x00,0x48,0x83,0xc1,0x01,0x80,0x39,0x00,0x75,0xf7,0x31,0xd2,0x0f,0x1f,0x44,0x00,0x00,0x44,0x0f,0xb6,0x04,0x16,0x44,0x88,0x04,0x11,0x48,0x83,0xc2,0x01,0x45,0x84,0xc0,0x75,0xee,0xc3};
constexpr uint8_t internal_strchr_code[] = {0x0f,0xb6,0x07,0x89,0xf2,0x40,0x38,0xc6,0x75,0x12,0xeb,0x1c,0x0f,0x1f,0x40,0x00,0x0f,0xb6,0x47,0x01,0x48,0x83,0xc7,0x01,0x38,0xd0,0x74,0x0c,0x84,0xc0,0x75,0xf0,0x31,0xc0,0xc3,0x0f,0x1f,0x44,0x00,0x00,0x48,0x89,0xf8,0xc3};
constexpr uint8_t internal_strcpy_s_code[] = {0x48,0x85,0xff,0x74,0x3e,0x48,0x85,0xf6,0x74,0x39,0x31,0xc0,0x48,0x85,0xd2,0x75,0x10,0xeb,0x2d,0x0f,0x1f,0x44,0x00,0x00,0x48,0x83,0xc0,0x01,0x48,0x39,0xf0,0x73,0x0f,0x0f,0xb6,0x0c,0x02,0x88,0x0c,0x07,0x84,0xc9,0x75,0xec,0x31,0xc0,0xc3,0x90,0xc6,0x07,0x00,0xb8,0x22,0x00,0x00,0x00,0xc3,0x0f,0x1f,0x80,0x00,0x00,0x00,0x00,0xc6,0x07,0x00,0xb8,0x16,0x00,0x00,0x00,0xc3};

// ABI metadata checked against shadPS4 kernel/file_system.{h,cpp}; original
// implementation below. POSIX variants carry their errno/TLS convention.
constexpr Binding bindings[] = {
    {"sceKernelOpen", "1G3lF1Gg1k8", PS4KernelService::open},
    {"sceKernelRead", "Cg4srZ6TKbU", PS4KernelService::read},
    {"sceKernelClose", "UK2Tl2DWUns", PS4KernelService::close},
    {"sceKernelLseek", "oib76F-12fk", PS4KernelService::lseek},
    {"sceKernelStat", "eV9wAD2riIA", PS4KernelService::stat},
    {"sceKernelFstat", "kBwCPsYX-m4", PS4KernelService::fstat},
    {"sceKernelMmap", "PGhQHd-dzv8", PS4KernelService::mmap},
    {"sceKernelMunmap", "cQke9UuBQOk", PS4KernelService::munmap},
    {"sceKernelMprotect", "vSMAm3cxYTY", PS4KernelService::mprotect},
    {"sceKernelClockGettime", "QBi7HCK03hw", PS4KernelService::clock_gettime},
    {"sceKernelClockGetres", "wRYVA5Zolso", PS4KernelService::clock_getres},
    {"sceKernelGettimeofday", "ejekcaNQNq0", PS4KernelService::gettimeofday},
    {"sceKernelGetProcessTime", "4J2sUJmuHZQ", PS4KernelService::process_time},
    // One nanosecond counter stands for both the process time counter and the TSC.
    {"sceKernelGetProcessTimeCounter", "fgxnMeTNUtY", PS4KernelService::process_counter},
    {"sceKernelGetProcessTimeCounterFrequency", "BNowx2l588E", PS4KernelService::counter_frequency},
    {"sceKernelReadTsc", "-2IRUCO--PM", PS4KernelService::process_counter},
    {"sceKernelGetTscFrequency", "1j3S3n-tTW4", PS4KernelService::counter_frequency},
    {"sceKernelSleep", "-ZR+hG7aDHw", PS4KernelService::kernel_sleep},
    {"sceKernelNanosleep", "QvsZxomvUHs", PS4KernelService::nanosleep},
    {"sceKernelGetCpumode", "VOx8NGmHXTs", PS4KernelService::succeed},
    {"sceKernelGetCurrentCpu", "g0VTBxfJyu0", PS4KernelService::succeed},
    // Semaphores and event flags (shadPS4 kernel/threads/semaphore.cpp, event_flag.cpp).
    {"sceKernelCreateSema", "188x57JYp0g", PS4KernelService::sema_create},
    {"sceKernelDeleteSema", "R1Jvn8bSCW8", PS4KernelService::sema_delete},
    {"sceKernelWaitSema", "Zxa0VhQVTsk", PS4KernelService::sema_wait},
    {"sceKernelPollSema", "12wOHk8ywb0", PS4KernelService::sema_poll},
    {"sceKernelSignalSema", "4czppHBiriw", PS4KernelService::sema_signal},
    {"sceKernelCancelSema", "4DM06U2BNEY", PS4KernelService::sema_cancel},
    {"sceKernelCreateEventFlag", "BpFoboUJoZU", PS4KernelService::flag_create},
    {"sceKernelDeleteEventFlag", "8mql9OcQnd4", PS4KernelService::flag_delete},
    {"sceKernelSetEventFlag", "IOnSvHzqu6A", PS4KernelService::flag_set},
    {"sceKernelClearEventFlag", "7uhBFWRAS60", PS4KernelService::flag_clear},
    {"sceKernelWaitEventFlag", "JTvBflhYazQ", PS4KernelService::flag_wait},
    {"sceKernelPollEventFlag", "9lvj5DjHZiA", PS4KernelService::flag_poll},
    {"sceKernelCancelEventFlag", "PZku4ZrXJqg", PS4KernelService::flag_cancel},
    {"scePthreadSelf", "aI+OeCz8xrQ", PS4KernelService::thread_self},
    {"scePthreadMutexInit", "cmo1RIYva9o", PS4KernelService::mutex_init},
    {"scePthreadMutexTrylock", "upoVrzMHFeE", PS4KernelService::mutex_trylock},
    {"scePthreadMutexUnlock", "tn3VlD0hG60", PS4KernelService::mutex_unlock},
    {"scePthreadMutexDestroy", "2Of0f+3mhhE", PS4KernelService::mutex_destroy},
    // NIDs from shadPS4 kernel/threads/mutex.cpp and condvar.cpp (Orbis variants).
    {"scePthreadMutexLock", "9UK1vLZQft4", PS4KernelService::mutex_lock},
    {"scePthreadCondInit", "2Tb92quprl0", PS4KernelService::cond_init},
    {"scePthreadCondDestroy", "g+PZd2hiacg", PS4KernelService::cond_destroy},
    {"scePthreadCondWait", "WKAXJ4XBPQ4", PS4KernelService::cond_wait},
    {"scePthreadCondTimedwait", "BmMjYxmew1w", PS4KernelService::cond_timedwait},
    {"scePthreadCondSignal", "kDh-NfxgMtE", PS4KernelService::cond_signal},
    {"scePthreadCondBroadcast", "JGgj7Uvrl+A", PS4KernelService::cond_broadcast},
    // NIDs from shadPS4 kernel/threads/pthread.cpp, pthread_attr.cpp and
    // mutex.cpp (Orbis variants). Scheduling, affinity, guard size and the
    // mutex protocol are accepted without effect.
    {"scePthreadDetach", "4qGrR6eoP9Y", PS4KernelService::thread_detach},
    {"scePthreadAttrInit", "nsYoNRywwNg", PS4KernelService::attr_init},
    {"scePthreadAttrDestroy", "62KCwEMmzcM", PS4KernelService::attr_destroy},
    {"scePthreadAttrSetdetachstate", "-Wreprtu0Qs", PS4KernelService::attr_set_detach},
    {"scePthreadAttrGetdetachstate", "JaRMy+QcpeU", PS4KernelService::attr_get_detach},
    {"scePthreadAttrSetstacksize", "UTXzJbWhhTE", PS4KernelService::attr_set_stack},
    {"scePthreadAttrGetstacksize", "-fA+7ZlGDQs", PS4KernelService::attr_get_stack},
    {"scePthreadAttrSetschedparam", "DzES9hQF4f4", PS4KernelService::attr_accept},
    {"scePthreadAttrSetinheritsched", "eXbUSpEaTsA", PS4KernelService::attr_accept},
    {"scePthreadAttrSetschedpolicy", "4+h9EzwKF4I", PS4KernelService::attr_accept},
    {"scePthreadAttrSetaffinity", "3qxgM4ezETA", PS4KernelService::attr_accept},
    {"scePthreadAttrSetguardsize", "El+cQ20DynU", PS4KernelService::attr_accept},
    {"scePthreadMutexattrInit", "F8bUHwAG284", PS4KernelService::mutexattr_init},
    {"scePthreadMutexattrInitForInternalLibc", "n2MMpvU8igI", PS4KernelService::mutexattr_init},
    {"scePthreadMutexattrDestroy", "smWEktiyyG0", PS4KernelService::mutexattr_destroy},
    {"scePthreadMutexattrSettype", "iMp8QpE+XO4", PS4KernelService::mutexattr_settype},
    {"scePthreadMutexattrGettype", "gquEhBrS2iw", PS4KernelService::mutexattr_gettype},
    {"scePthreadMutexattrSetprotocol", "1FGvU0i9saQ", PS4KernelService::mutexattr_accept},
    // NIDs from shadPS4 kernel/threads/pthread.cpp (Orbis variants).
    {"scePthreadCreate", "6UgtwV+0zb4", PS4KernelService::thread_create},
    {"scePthreadJoin", "onNY9Byn-W8", PS4KernelService::thread_join},
    {"scePthreadExit", "3kg7rT0NQIs", PS4KernelService::thread_exit},
    // NID from shadPS4 kernel/threads/tcb.cpp (RegisterRtld).
    {"__tls_get_addr", "vNe1w4diLCs", PS4KernelService::tls_get_addr},
    // What a game's libc.prx imports. NIDs from shadPS4 kernel/*.cpp and
    // threads/*.cpp; the last few, absent there, from the NID of their name.
    // POSIX-convention functions set the thread's errno and return -1.
    {"__Error", "9BcDykPmo1I", PS4KernelService::errno_location, "libkernel", true},
    {"exit", "6Z83sYWFlA8", PS4KernelService::process_exit, "libkernel", true, true},
    {"__stack_chk_fail", "Ou3iL1abvng", PS4KernelService::abort_process, "libkernel", true, true},
    {"sceKernelDebugRaiseException", "OMDRKKAZ8I4", PS4KernelService::abort_process, "libkernel", false, true},
    {"sceKernelDebugRaiseExceptionOnReleaseMode", "zE-wXIZjLoM", PS4KernelService::abort_process, "libkernel", false, true},
    {"nanosleep", "NhpspxdjEKU", PS4KernelService::nanosleep, "libkernel", true},
    {"_nanosleep", "yS8U2TGCe1A", PS4KernelService::nanosleep, "libkernel", true},
    {"sceKernelUsleep", "1jfXLRVzisc", PS4KernelService::usleep},
    {"clock_gettime", "lLMT9vJAck0", PS4KernelService::clock_gettime, "libkernel", true},
    {"gettimeofday", "n88vx3C5nW8", PS4KernelService::gettimeofday, "libkernel", true},
    {"getpagesize", "k+AXqu2-eBc", PS4KernelService::page_size, "libkernel", true},
    // POSIX pthread_* over the same services (pthread_token: errno results).
    {"pthread_mutex_init", "ttHNfU+qDBU", PS4KernelService::mutex_init},
    {"pthread_mutex_destroy", "ltCfaGr2JGE", PS4KernelService::mutex_destroy},
    {"pthread_mutex_lock", "7H0iTOciTLo", PS4KernelService::mutex_lock},
    {"pthread_mutex_unlock", "2Z+PpY6CaJg", PS4KernelService::mutex_unlock},
    {"pthread_mutex_trylock", "K-jXhbt2gn4", PS4KernelService::mutex_trylock},
    {"pthread_mutexattr_init", "dQHWEsJtoE4", PS4KernelService::mutexattr_init},
    {"pthread_mutexattr_destroy", "HF7lK46xzjY", PS4KernelService::mutexattr_destroy},
    {"pthread_mutexattr_settype", "mDmgMOGVUqg", PS4KernelService::mutexattr_settype},
    {"pthread_mutexattr_gettype", "GZFlI7RhuQo", PS4KernelService::mutexattr_gettype},
    // FreeBSD's kind: the same values as the type.
    {"pthread_mutexattr_setkind_np", "J9rlRuQ8H5s", PS4KernelService::mutexattr_settype},
    {"pthread_mutexattr_getkind_np", "U6SNV+RnyLQ", PS4KernelService::mutexattr_kind, "libkernel", true},
    {"pthread_timedjoin_np", "PkS44IGrDkM", PS4KernelService::thread_timedjoin},
    // Garbage collectors' stop-the-world (Mono, Boehm): see GuestControls.
    {"pthread_suspend_user_context_np", "cfjAjVTFG6A", PS4KernelService::thread_suspend},
    {"pthread_resume_user_context_np", "QRdE7dBfNks", PS4KernelService::thread_resume},
    {"pthread_get_user_context_np", "YkGOXpJEtO8", PS4KernelService::thread_get_context},
    {"pthread_suspend_np", "4e9dMKt+UYA", PS4KernelService::thread_suspend},
    {"pthread_resume_np", "BYM3L--ojzI", PS4KernelService::thread_resume},
    {"pthread_attr_setcreatesuspend_np", "Q2y5IqSDZGs", PS4KernelService::succeed},
    {"__pthread_cleanup_push_imp", "1xvtUVx1-Sg", PS4KernelService::cleanup_push},
    {"__pthread_cleanup_pop_imp", "iWsFlYMf3Kw", PS4KernelService::cleanup_pop},
    {"pthread_cleanup_push", "4ZeZWcMsAV0", PS4KernelService::cleanup_push},
    {"pthread_cleanup_pop", "RVxb0Ssa5t0", PS4KernelService::cleanup_pop},
    // libSceNpCommon, and libSceNpCommonCompat of the same module.
    {"sceNpMutexInit", "uEwag-0YZPc", PS4KernelService::np_mutex_init, "libSceNpCommon"},
    {"sceNpLwMutexInit", "1CiXI-MyEKs", PS4KernelService::np_mutex_init, "libSceNpCommon"},
    {"sceNpMutexLock", "r9Bet+s6fKc", PS4KernelService::mutex_lock, "libSceNpCommon"},
    {"sceNpLwMutexLock", "18j+qk6dRwk", PS4KernelService::mutex_lock, "libSceNpCommon"},
    {"sceNpMutexUnlock", "oZyb9ktuCpA", PS4KernelService::mutex_unlock, "libSceNpCommon"},
    {"sceNpLwMutexUnlock", "CQG2oyx1-nM", PS4KernelService::mutex_unlock, "libSceNpCommon"},
    {"sceNpMutexTryLock", "DuslmoqQ+nk", PS4KernelService::mutex_trylock, "libSceNpCommon"},
    {"sceNpLwMutexTryLock", "hp0kVgu5Fxw", PS4KernelService::mutex_trylock, "libSceNpCommon"},
    {"sceNpMutexDestroy", "lQ11BpMM4LU", PS4KernelService::mutex_destroy, "libSceNpCommon"},
    {"sceNpLwMutexDestroy", "4zxevggtYrQ", PS4KernelService::mutex_destroy, "libSceNpCommon"},
    {"sceNpCondInit", "q2tsVO3lM4A", PS4KernelService::np_cond_init, "libSceNpCommon"},
    {"sceNpCondDestroy", "1a+iY5YUJcI", PS4KernelService::cond_destroy, "libSceNpCommon"},
    {"sceNpCondSignal", "uMJFOA62mVU", PS4KernelService::cond_signal, "libSceNpCommon"},
    {"sceNpCondTimedwait", "ss2xO9IJxKQ", PS4KernelService::np_cond_timedwait, "libSceNpCommon"},
    {"sceNpCreateThread", "fhJ5uKzcn0w", PS4KernelService::np_thread_create, "libSceNpCommon"},
    {"sceNpJoinThread", "EjMsfO3GCIA", PS4KernelService::thread_join, "libSceNpCommon"},
    {"sceNpCmpNpId", "i8UmXTSq7N4", PS4KernelService::np_cmp_npid, "libSceNpCommon"},
    {"sceNpCmpNpIdInOrder", "TcwEFnakiSc", PS4KernelService::np_cmp_npid_order, "libSceNpCommon"},
    {"sceNpCmpOnlineId", "dj+O5aD2a0Q", PS4KernelService::np_cmp_online_id, "libSceNpCommon"},
    {"sceNpGetPlatformType", "sXVQUIGmk2U", PS4KernelService::np_platform_type, "libSceNpCommon"},
    {"sceNpGetSystemClockUsec", "PVVsRmMkO1g", PS4KernelService::np_clock_usec, "libSceNpCommon"},
    {"sceNpIntIsValidOnlineId", "hkeX9iuCwlI", PS4KernelService::np_valid_online_id, "libSceNpCommon"},
    {"sceNpGetSdkVersion", "Pglk7zFj0DI", PS4KernelService::np_sdk_version, "libSceNpCommon"},
    // What the NpToolkit modules register with the system: nothing ever calls back.
    {"sceNetCtlRegisterCallbackForNpToolkit", "wIsKy+TfeLs", PS4KernelService::netctl_callback, "libSceNetCtlForNpToolkit", false, false, 0, nullptr, 0, "libSceNetCtl"},
    {"sceNetCtlUnregisterCallbackForNpToolkit", "2oUqKR5odGc", PS4KernelService::succeed, "libSceNetCtlForNpToolkit", false, false, 0, nullptr, 0, "libSceNetCtl"},
    {"sceNetCtlCheckCallbackForNpToolkit", "u5oqtlIP+Fw", PS4KernelService::succeed, "libSceNetCtlForNpToolkit", false, false, 0, nullptr, 0, "libSceNetCtl"},
    {"sceNetCtlClearEventForNpToolkit", "saYB0b2ZWtI", PS4KernelService::succeed, "libSceNetCtlForNpToolkit", false, false, 0, nullptr, 0, "libSceNetCtl"},
    {"sceNpCheckCallbackForLib", "JELHf4xPufo", PS4KernelService::succeed, "libSceNpManagerForToolkit", false, false, 0, nullptr, 0, "libSceNpManager"},
    {"sceNpRegisterStateCallbackForToolkit", "0c7HbXRKUt4", PS4KernelService::succeed, "libSceNpManagerForToolkit", false, false, 0, nullptr, 0, "libSceNpManager"},
    {"sceNpUnregisterStateCallbackForToolkit", "YIvqqvJyjEc", PS4KernelService::succeed, "libSceNpManagerForToolkit", false, false, 0, nullptr, 0, "libSceNpManager"},
    {"sceNpCheckCallbackForLib", "JELHf4xPufo", PS4KernelService::succeed, "libSceNpManager"},
    {"sceUserServiceRegisterEventCallback", "wuI7c7UNk0A", PS4KernelService::succeed, "libSceUserService"},
    {"sceUserServiceUnregisterEventCallback", "spW--yoLQ9o", PS4KernelService::succeed, "libSceUserService"},
    {"sceUserServiceRegisterEventCallback", "wuI7c7UNk0A", PS4KernelService::succeed, "libSceUserServiceForNpToolkit", false, false, 0, nullptr, 0, "libSceUserService"},
    {"sceUserServiceUnregisterEventCallback", "spW--yoLQ9o", PS4KernelService::succeed, "libSceUserServiceForNpToolkit", false, false, 0, nullptr, 0, "libSceUserService"},
    {"sceCoredumpUnregisterCoredumpHandler", "fFkhOgztiCA", PS4KernelService::succeed, "libSceCoredump", false, false, 0, nullptr, 0, "libkernel"},
    {"sceImeParamInit", "WmYDzdC4EHI", PS4KernelService::ime_param_init, "libSceIme"},
    // libSceFont and libSceFontFt (maxps4_ps4_font.h).
    {"sceFontMemoryInit", "whrS4oksXc4", PS4KernelService::font_memory_init, "libSceFont"},
    {"sceFontMemoryTerm", "h6hIgxXEiEc", PS4KernelService::font_memory_term, "libSceFont"},
    {"sceFontCreateLibrary", "nWrfPI4Okmg", PS4KernelService::font_create_library, "libSceFont"},
    {"sceFontCreateLibraryWithEdition", "n590hj5Oe-k", PS4KernelService::font_create_library_edition, "libSceFont"},
    {"sceFontDestroyLibrary", "FXP359ygujs", PS4KernelService::font_destroy_library, "libSceFont"},
    {"sceFontCreateRenderer", "u5fZd3KZcs0", PS4KernelService::font_create_renderer, "libSceFont"},
    {"sceFontCreateRendererWithEdition", "WaSFJoRWXaI", PS4KernelService::font_create_renderer_edition, "libSceFont"},
    {"sceFontDestroyRenderer", "exAxkyVLt0s", PS4KernelService::font_destroy_renderer, "libSceFont"},
    {"sceFontSupportSystemFonts", "SsRbbCiWoGw", PS4KernelService::font_library_call, "libSceFont"},
    {"sceFontSupportExternalFonts", "mz2iTY0MK4A", PS4KernelService::font_library_call, "libSceFont"},
    {"sceFontAttachDeviceCacheBuffer", "CUKn5pX-NVY", PS4KernelService::font_library_call, "libSceFont"},
    {"sceFontDettachDeviceCacheBuffer", "UuY-OJF+f0k", PS4KernelService::font_library_call, "libSceFont"},
    {"sceFontClearDeviceCache", "I9R5VC6eZWo", PS4KernelService::font_library_call, "libSceFont"},
    {"sceFontSetFontsOpenMode", "kihFGYJee7o", PS4KernelService::font_library_call, "libSceFont"},
    {"sceFontOpenFontSet", "cKYtVmeSTcw", PS4KernelService::font_open_set, "libSceFont"},
    {"sceFontOpenFontFile", "RvXyHMUiLhE", PS4KernelService::font_open_file, "libSceFont"},
    {"sceFontOpenFontMemory", "KXUpebrFk1U", PS4KernelService::font_open_memory, "libSceFont"},
    {"sceFontOpenFontInstance", "JzCH3SCFnAU", PS4KernelService::font_open_instance, "libSceFont"},
    {"sceFontCloseFont", "vzHs3C8lWJk", PS4KernelService::font_close, "libSceFont"},
    {"sceFontGetLibrary", "LzmHDnlcwfQ", PS4KernelService::font_get_library, "libSceFont"},
    {"sceFontSetScalePixel", "N1EBMeGhf7E", PS4KernelService::font_set_scale_pixel, "libSceFont"},
    {"sceFontSetScalePoint", "sw65+7wXCKE", PS4KernelService::font_set_scale_point, "libSceFont"},
    {"sceFontGetScalePixel", "CkVmLoCNN-8", PS4KernelService::font_get_scale_pixel, "libSceFont"},
    {"sceFontGetScalePoint", "GoF2bhB7LYk", PS4KernelService::font_get_scale_point, "libSceFont"},
    {"sceFontSetResolutionDpi", "I1acwR7Qp8E", PS4KernelService::font_set_dpi, "libSceFont"},
    {"sceFontSetupRenderScalePixel", "6vGCkkQJOcI", PS4KernelService::font_render_scale_pixel, "libSceFont"},
    {"sceFontSetupRenderScalePoint", "nMZid4oDfi4", PS4KernelService::font_render_scale_point, "libSceFont"},
    {"sceFontGetRenderScalePixel", "EY38A01lq2k", PS4KernelService::font_get_render_scale_pixel, "libSceFont"},
    {"sceFontGetRenderScalePoint", "FEafYUcxEGo", PS4KernelService::font_get_render_scale_point, "libSceFont"},
    {"sceFontSetEffectSlant", "TMtqoFQjjbA", PS4KernelService::font_set_slant, "libSceFont"},
    {"sceFontGetEffectSlant", "ynSqYL8VpoA", PS4KernelService::font_get_slant, "libSceFont"},
    {"sceFontSetEffectWeight", "v0phZwa4R5o", PS4KernelService::font_set_weight, "libSceFont"},
    {"sceFontGetEffectWeight", "d7dDgRY+Bzw", PS4KernelService::font_get_weight, "libSceFont"},
    {"sceFontSetupRenderEffectSlant", "lz9y9UFO2UU", PS4KernelService::font_render_slant, "libSceFont"},
    {"sceFontGetRenderEffectSlant", "Gqa5Pp7y4MU", PS4KernelService::font_get_render_slant, "libSceFont"},
    {"sceFontSetupRenderEffectWeight", "XIGorvLusDQ", PS4KernelService::font_render_weight, "libSceFont"},
    {"sceFontGetRenderEffectWeight", "woOjHrkjIYg", PS4KernelService::font_get_render_weight, "libSceFont"},
    {"sceFontBindRenderer", "3OdRkSjOcog", PS4KernelService::font_bind, "libSceFont"},
    {"sceFontUnbindRenderer", "1QjhKxrsOB8", PS4KernelService::font_unbind, "libSceFont"},
    {"sceFontRebindRenderer", "Z2cdsqJH+5k", PS4KernelService::font_call, "libSceFont"},
    {"sceFontGetHorizontalLayout", "imxVx8lm+KM", PS4KernelService::font_horizontal_layout, "libSceFont"},
    {"sceFontGetVerticalLayout", "3BrWWFU+4ts", PS4KernelService::font_vertical_layout, "libSceFont"},
    {"sceFontGetCharGlyphMetrics", "L97d+3OgMlE", PS4KernelService::font_glyph_metrics, "libSceFont"},
    {"sceFontGetRenderCharGlyphMetrics", "IQtleGLL5pQ", PS4KernelService::font_render_glyph_metrics, "libSceFont"},
    {"sceFontGetKerning", "sDuhHGNhHvE", PS4KernelService::font_kerning, "libSceFont"},
    {"sceFontRenderSurfaceInit", "gdUCnU0gHdI", PS4KernelService::font_surface_init, "libSceFont"},
    {"sceFontRenderSurfaceSetScissor", "vRxf4d0ulPs", PS4KernelService::font_surface_scissor, "libSceFont"},
    {"sceFontRenderSurfaceSetStyleFrame", "0hr-w30SjiI", PS4KernelService::font_surface_style, "libSceFont"},
    {"sceFontRenderCharGlyphImage", "3G4zhgKuxE8", PS4KernelService::font_render_glyph, "libSceFont"},
    {"sceFontRenderCharGlyphImageHorizontal", "kAenWy1Zw5o", PS4KernelService::font_render_glyph, "libSceFont"},
    {"sceFontRenderCharGlyphImageVertical", "i6UNdSig1uE", PS4KernelService::font_render_glyph, "libSceFont"},
    {"sceFontStyleFrameInit", "la2AOWnHEAc", PS4KernelService::font_style_init, "libSceFont"},
    {"sceFontStyleFrameSetScalePixel", "da4rQ4-+p-4", PS4KernelService::font_style_scale_pixel, "libSceFont"},
    {"sceFontStyleFrameSetScalePoint", "O997laxY-Ys", PS4KernelService::font_style_scale_point, "libSceFont"},
    {"sceFontStyleFrameUnsetScale", "bePC0L0vQWY", PS4KernelService::font_style_unset_scale, "libSceFont"},
    {"sceFontStyleFrameUnsetEffectSlant", "dUmABkAnVgk", PS4KernelService::font_style_unset_slant, "libSceFont"},
    {"sceFontStyleFrameUnsetEffectWeight", "hwsuXgmKdaw", PS4KernelService::font_style_unset_weight, "libSceFont"},
    {"sceFontStyleFrameSetResolutionDpi", "dB4-3Wdwls8", PS4KernelService::font_style_dpi, "libSceFont"},
    {"sceFontStyleFrameSetEffectSlant", "394sckksiCU", PS4KernelService::font_style_slant, "libSceFont"},
    {"sceFontStyleFrameSetEffectWeight", "faw77-pEBmU", PS4KernelService::font_style_weight, "libSceFont"},
    {"sceFontStyleFrameGetScalePixel", "2QfqfeLblbg", PS4KernelService::font_style_get_scale_pixel, "libSceFont"},
    {"sceFontSelectLibraryFt", "oM+XCzVG3oM", PS4KernelService::font_select_library, "libSceFontFt"},
    {"sceFontSelectRendererFt", "Xx974EW-QFY", PS4KernelService::font_select_renderer, "libSceFontFt"},
    {"sceFontSelectGlyphsFt", "ojW+VKl4Ehs", PS4KernelService::font_select_glyphs, "libSceFontFt"},
    {"sceFontFtSupportTrueType", "4BAhDLdrzUI", PS4KernelService::succeed, "libSceFontFt"},
    {"sceFontFtSupportOpenType", "oakL15-mBtc", PS4KernelService::succeed, "libSceFontFt"},
    {"sceFontFtSupportOpenTypeOtf", "dcQeaDr8UJc", PS4KernelService::succeed, "libSceFontFt"},
    {"sceFontFtSupportOpenTypeTtf", "2KXS-HkZT3c", PS4KernelService::succeed, "libSceFontFt"},
    {"sceFontFtSupportSystemFonts", "+ehNXJPUyhk", PS4KernelService::succeed, "libSceFontFt"},
    {"sceFontFtSupportFontFormats", "+jqQjsancTs", PS4KernelService::succeed, "libSceFontFt"},
    {"sceFontFtInitAliases", "e60aorDdpB8", PS4KernelService::succeed, "libSceFontFt"},
    {"sceFontFtTermAliases", "w5sfH9r8ZJ4", PS4KernelService::succeed, "libSceFontFt"},
    {"sceNpMutexInit", "uEwag-0YZPc", PS4KernelService::np_mutex_init, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpLwMutexInit", "1CiXI-MyEKs", PS4KernelService::np_mutex_init, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpMutexLock", "r9Bet+s6fKc", PS4KernelService::mutex_lock, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpLwMutexLock", "18j+qk6dRwk", PS4KernelService::mutex_lock, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpMutexUnlock", "oZyb9ktuCpA", PS4KernelService::mutex_unlock, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpLwMutexUnlock", "CQG2oyx1-nM", PS4KernelService::mutex_unlock, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpMutexTryLock", "DuslmoqQ+nk", PS4KernelService::mutex_trylock, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpLwMutexTryLock", "hp0kVgu5Fxw", PS4KernelService::mutex_trylock, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpMutexDestroy", "lQ11BpMM4LU", PS4KernelService::mutex_destroy, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpLwMutexDestroy", "4zxevggtYrQ", PS4KernelService::mutex_destroy, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpCondInit", "q2tsVO3lM4A", PS4KernelService::np_cond_init, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpCondDestroy", "1a+iY5YUJcI", PS4KernelService::cond_destroy, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpCondSignal", "uMJFOA62mVU", PS4KernelService::cond_signal, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpCondTimedwait", "ss2xO9IJxKQ", PS4KernelService::np_cond_timedwait, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpCreateThread", "fhJ5uKzcn0w", PS4KernelService::np_thread_create, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpJoinThread", "EjMsfO3GCIA", PS4KernelService::thread_join, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpCmpNpId", "i8UmXTSq7N4", PS4KernelService::np_cmp_npid, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpCmpNpIdInOrder", "TcwEFnakiSc", PS4KernelService::np_cmp_npid_order, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpCmpOnlineId", "dj+O5aD2a0Q", PS4KernelService::np_cmp_online_id, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpGetPlatformType", "sXVQUIGmk2U", PS4KernelService::np_platform_type, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpGetSystemClockUsec", "PVVsRmMkO1g", PS4KernelService::np_clock_usec, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"sceNpIntIsValidOnlineId", "hkeX9iuCwlI", PS4KernelService::np_valid_online_id, "libSceNpCommonCompat", false, false, 0, nullptr, 0, "libSceNpCommon"},
    {"pthread_mutexattr_setprotocol", "5txKfcMUAok", PS4KernelService::mutexattr_accept},
    {"pthread_cond_init", "0TyVk4MSLt0", PS4KernelService::cond_init},
    {"pthread_cond_destroy", "RXXqi4CtF8w", PS4KernelService::cond_destroy},
    {"pthread_cond_wait", "Op8TBGY5KHg", PS4KernelService::cond_wait},
    {"pthread_cond_timedwait", "27bAgiJmOh0", PS4KernelService::cond_timedwait},
    // reltimedwait_np takes microseconds: its own service, so that the FEX gate does
    // not read them as pthread_cond_timedwait's absolute timespec.
    {"pthread_cond_reltimedwait_np", "K953PF5u6Pc", PS4KernelService::cond_reltimedwait},
    {"pthread_mutex_isowned_np", "gKqzW-zWhvY", PS4KernelService::mutex_isowned},
    {"scePthreadMutexIsowned", "W6OrTBO95UY", PS4KernelService::mutex_isowned},
    {"pthread_cond_signal", "2MOy+rUfuhQ", PS4KernelService::cond_signal},
    {"pthread_cond_broadcast", "mkx2fVhNMsg", PS4KernelService::cond_broadcast},
    {"pthread_condattr_init", "mKoTx03HRWA", PS4KernelService::succeed},
    {"pthread_condattr_destroy", "dJcuQVn6-Iw", PS4KernelService::succeed},
    {"pthread_create", "OxhIB8LB-PQ", PS4KernelService::thread_create},
    {"pthread_join", "h9CcP3J0oVM", PS4KernelService::thread_join},
    {"pthread_detach", "+U1R4WtXvoc", PS4KernelService::thread_detach},
    {"pthread_exit", "FJrT5LuUBAU", PS4KernelService::thread_exit},
    {"pthread_self", "EotR8a3ASf4", PS4KernelService::thread_self},
    {"pthread_key_create", "mqULNdimTn0", PS4KernelService::key_create},
    {"pthread_key_delete", "6BpEZuDT7YI", PS4KernelService::key_delete},
    {"pthread_setspecific", "WrOLvHU0yQM", PS4KernelService::set_specific},
    {"pthread_attr_init", "wtkt-teR1so", PS4KernelService::attr_init},
    {"pthread_attr_destroy", "zHchY8ft5pk", PS4KernelService::attr_destroy},
    {"pthread_attr_setstacksize", "2Q0z6rnBrTE", PS4KernelService::attr_set_stack},
    {"pthread_attr_getstacksize", "0qOtCR-ZHck", PS4KernelService::attr_get_stack},
    {"pthread_attr_setdetachstate", "E+tyo3lp5Lw", PS4KernelService::attr_set_detach},
    {"pthread_attr_getdetachstate", "VUT1ZSrHT0I", PS4KernelService::attr_get_detach},
    {"pthread_attr_setschedparam", "euKRgm0Vn2M", PS4KernelService::attr_accept},
    {"pthread_attr_setinheritsched", "7ZlAakEf0Qg", PS4KernelService::attr_accept},
    {"pthread_attr_setguardsize", "JKyG3SWyA10", PS4KernelService::attr_accept},
    {"pthread_rwlock_init", "ytQULN-nhL4", PS4KernelService::rwlock_init},
    {"pthread_rwlock_destroy", "1471ajPzxh0", PS4KernelService::rwlock_destroy},
    {"pthread_rwlock_rdlock", "iGjsr1WAtI0", PS4KernelService::rwlock_rdlock},
    {"pthread_rwlock_wrlock", "sIlRvQqsN2Y", PS4KernelService::rwlock_wrlock},
    {"pthread_rwlock_tryrdlock", "SFxTMOfuCkE", PS4KernelService::rwlock_tryrdlock},
    {"pthread_rwlock_trywrlock", "XhWHn6P5R7U", PS4KernelService::rwlock_trywrlock},
    {"pthread_rwlock_unlock", "EgmLo6EWgso", PS4KernelService::rwlock_unlock},
    {"pthread_setname_np", "cB4rMoKU4UI", PS4KernelService::succeed},
    {"pthread_set_name_np", "oxMp8uPqa+U", PS4KernelService::succeed},
    // Mortal Kombat Trilogy (CUSA53178) names its threads with it once at boot.
    {"scePthreadRename", "GBUY7ywdULE", PS4KernelService::succeed},
    {"pthread_once", "Z4QosVuAsA0", PS4KernelService::once, "libkernel", false, false, 0, once_code, sizeof(once_code)},
    {"sched_yield", "6XG4B33N09g", PS4KernelService::yield, "libkernel", true},
    {"pthread_yield", "T72hz6ffq08", PS4KernelService::yield, "libkernel", true},
    {"pthread_equal", "3PtV6p3QNX4", PS4KernelService::thread_equal, "libkernel", true},
    {"pthread_getspecific", "eoht7mQOCmo", PS4KernelService::get_specific, "libkernel", true},
    {"scePthreadSetspecific", "+BzXYkqYeLE", PS4KernelService::set_specific},
    {"scePthreadKeyCreate", "geDaqgH9lTg", PS4KernelService::key_create},
    {"scePthreadKeyDelete", "PrdHuuDekhY", PS4KernelService::key_delete},
    {"scePthreadOnce", "14bOACANTBo", PS4KernelService::once, "libkernel", false, false, 0, once_code, sizeof(once_code)},
    {"scePthreadRwlockInit", "6ULAa0fq4jA", PS4KernelService::rwlock_init},
    {"scePthreadRwlockDestroy", "BB+kb08Tl9A", PS4KernelService::rwlock_destroy},
    {"scePthreadRwlockRdlock", "Ox9i0c7L5w0", PS4KernelService::rwlock_rdlock},
    {"scePthreadRwlockWrlock", "mqdNorrB+gI", PS4KernelService::rwlock_wrlock},
    {"scePthreadRwlockTryrdlock", "XD3mDeybCnk", PS4KernelService::rwlock_tryrdlock},
    {"scePthreadRwlockTrywrlock", "bIHoZCTomsI", PS4KernelService::rwlock_trywrlock},
    {"scePthreadRwlockUnlock", "+L98PIbGttk", PS4KernelService::rwlock_unlock},
    {"scePthreadSetprio", "W0Hpm2X0uPE", PS4KernelService::succeed},
    {"scePthreadGetprio", "1tKyG7RlMJo", PS4KernelService::thread_getprio},
    {"scePthreadGetaffinity", "rcrVFJsQWRY", PS4KernelService::thread_getaffinity},
    {"scePthreadSetaffinity", "bt3CTBKmGyI", PS4KernelService::succeed},
    {"scePthreadAttrGetaffinity", "8+s5BzZjxSg", PS4KernelService::attr_getaffinity},
    {"scePthreadAttrGet", "x1X76arYMxU", PS4KernelService::attr_get_np},
    {"sigprocmask", "aPcyptbOiZs", PS4KernelService::sig_mask, "libkernel", true},
    {"_sigprocmask", "6xVpy0Fdq+I", PS4KernelService::sig_mask, "libkernel", true},
    {"sigfillset", "VkTAsrZDcJ0", PS4KernelService::sigfillset, "libkernel", true},
    {"signal", "VADc3MNQ3cM", PS4KernelService::signal, "libkernel", true},
    {"sceKernelIsNeoMode", "WslcK1FQcGI", PS4KernelService::succeed},
    // A retail console's process: CEX, sandboxed, a PS4 SoC (shadPS4, from hardware).
    {"sceKernelIsCEX", "8aCOCGoRkUI", PS4KernelService::answer_true},
    {"sceKernelIsInSandbox", "xeu-pV8wkKs", PS4KernelService::answer_true},
    {"sceKernelGetMainSocId", "0vTn5IDMU9A", PS4KernelService::main_soc_id},
    {"sceKernelGetAppInfo", "G-MYv5erXaU", PS4KernelService::app_info},
    {"sceKernelTitleWorkaroundIsEnabled", "1yca4VvfcNA", PS4KernelService::title_workaround},
    {"sceKernelGetDirectMemoryType", "BC+OG5m9+bw", PS4KernelService::direct_type},
    {"sceKernelMemoryPoolGetBlockStats", "bvD+95Q6asU", PS4KernelService::pool_block_stats},
    {"sceKernelDebugOutText", "9JYNqN6jAKI", PS4KernelService::debug_text},
    {"sceKernelIsAddressSanitizerEnabled", "jh+8XiK4LeE", PS4KernelService::succeed},
    {"sceKernelConvertUtcToLocaltime", "-o5uEDpN+oY", PS4KernelService::utc_to_local},
    {"sceKernelConvertLocaltimeToUtc", "0NTHN1NKONI", PS4KernelService::local_to_utc},
    {"sceKernelGetProcParam", "959qrazPIrg", PS4KernelService::proc_param},
    {"_sceKernelRtldSetApplicationHeapAPI", "p5EcQeEeJAE", PS4KernelService::succeed},
    {"sceKernelGetModuleInfoFromAddr", "f7KBOafysXo", PS4KernelService::module_info_ex},
    {"sceKernelGetModuleInfo", "kUpgrXIrz7Q", PS4KernelService::module_info},
    {"sceKernelGetModuleInfoInternal", "HZO7xOos4xc", PS4KernelService::module_info_ex},
    {"sceKernelGetModuleInfoForUnwind", "RpQJJVKTiFM", PS4KernelService::module_info_unwind},
    // The game's own modules are all loaded at boot (load_game): loading one
    // again only gives its handle, unloading has nothing to do.
    {"sceKernelLoadStartModule", "wzvqT4UqKX8", PS4KernelService::module_load_start},
    {"sceKernelStopUnloadModule", "QKd0qM58Qes", PS4KernelService::succeed},
    {"sceKernelDlsym", "LwG8g3niqwA", PS4KernelService::module_dlsym},
    {"sceKernelGetModuleList", "IuxnUuXk6Bg", PS4KernelService::module_list},
    {"sceKernelInternalMemoryGetModuleSegmentInfo", "-YTW+qXc3CQ", PS4KernelService::module_info_from_addr},
    {"__elf_phdr_match_addr", "Fjc4-n1+y2g", PS4KernelService::succeed, "libkernel", true},
    {"sceKernelPrintBacktraceWithModuleInfo", "Wl2o5hOVZdw", PS4KernelService::succeed},
    {"_is_signal_return", "crb5j7mkk1c", PS4KernelService::succeed, "libkernel", true},
    {"sigreturn", "mo0bFmWppIw", PS4KernelService::succeed, "libkernel", true},
    {"__pthread_cxa_finalize", "kbw4UHHSYy0", PS4KernelService::succeed, "libkernel", true},
    {"(libkernel hHlZQUnlxSM)", "hHlZQUnlxSM", PS4KernelService::succeed},
    // Event queue ABI/NIDs: shadPS4 kernel/equeue.cpp. GPU/display filters are
    // deliberately not registered until their actual producers exist.
    {"sceKernelCreateEqueue", "D0OdFMjp46I", PS4KernelService::equeue_create},
    {"sceKernelDeleteEqueue", "jpFjmgAC5AE", PS4KernelService::equeue_delete},
    {"sceKernelWaitEqueue", "fzyMKs9kim0", PS4KernelService::equeue_wait},
    {"sceKernelAddUserEvent", "4R6-OvI2cEA", PS4KernelService::user_event_add},
    {"sceKernelAddTimerEvent", "57ZK+ODEXWY", PS4KernelService::timer_event_add},
    {"sceKernelDeleteTimerEvent", "YWQFUyXIVdU", PS4KernelService::timer_event_delete},
    {"sceKernelAddHRTimerEvent", "R74tt43xP6k", PS4KernelService::hrtimer_event_add},
    {"sceKernelDeleteHRTimerEvent", "J+LF6LwObXU", PS4KernelService::hrtimer_event_delete},
    {"sceKernelAddUserEventEdge", "WDszmSbWuDk", PS4KernelService::user_event_add_edge},
    {"sceKernelDeleteUserEvent", "LJDwdSNTnDg", PS4KernelService::user_event_delete},
    {"sceKernelTriggerUserEvent", "F6e0kwo4cnk", PS4KernelService::user_event_trigger},
    {"sceKernelGetEventId", "mJ7aghmgvfc", PS4KernelService::event_id},
    {"sceKernelGetEventFilter", "23CPPI1tyBY", PS4KernelService::event_filter},
    {"sceKernelGetEventData", "kwGyyjohI50", PS4KernelService::event_data},
    {"sceKernelGetEventFflags", "Q0qr9AyqJSk", PS4KernelService::event_fflags},
    {"sceKernelGetEventError", "Uu-iDFC9aUc", PS4KernelService::event_error},
    {"sceKernelGetEventUserData", "vz+pg2zdopI", PS4KernelService::event_user_data},
    {"sceGnmAddEqEvent", "b0xyllnVY-I", PS4KernelService::graphics_event_add, "libSceGnmDriver"},
    {"sceGnmDeleteEqEvent", "PVT+fuoS9gU", PS4KernelService::graphics_event_delete, "libSceGnmDriver"},
    {"sceGnmGetEqEventType", "UoYY0DWMC0U", PS4KernelService::event_data, "libSceGnmDriver"},
    {"scePadInit", "hv1luiJrqQM", PS4KernelService::pad_init, "libScePad"},
    {"sceGnmDrawIndexAuto", "GGsn7jMTxw4", PS4KernelService::gnm_draw_auto, "libSceGnmDriver"},
    {"sceGnmSubmitCommandBuffers", "zwY0YV91TTI", PS4KernelService::gnm_submit, "libSceGnmDriver"},
    {"sceGnmAreSubmitsAllowed", "b08AgtPlHPg", PS4KernelService::gnm_allowed, "libSceGnmDriver"},
    {"sceGnmSubmitDone", "yvZ73uQUqrk", PS4KernelService::gnm_done, "libSceGnmDriver"},
    {"sceGnmSubmitAndFlipCommandBuffers", "xbxNatawohc", PS4KernelService::gnm_submit_flip, "libSceGnmDriver"},
    {"sceGnmDrawIndex", "HlTPoZ-oY7Y", PS4KernelService::gnm_draw_index, "libSceGnmDriver"},
    {"sceGnmSetVgtControl", "cFCp0NX8wf0", PS4KernelService::gnm_vgt, "libSceGnmDriver"},
    {"sceGnmSetVsShader", "gAhCn6UiU4Y", PS4KernelService::gnm_vs, "libSceGnmDriver"},
    {"sceGnmSetPsShader350", "5uFKckiJYRM", PS4KernelService::gnm_ps350, "libSceGnmDriver"},
    {"sceGnmSetCsShaderWithModifier", "Kx-h-nWQJ8A", PS4KernelService::gnm_cs, "libSceGnmDriver"},
    {"sceGnmDispatchDirect", "0BzLGljcwBo", PS4KernelService::gnm_dispatch, "libSceGnmDriver"},
    {"sceGnmSetEmbeddedVsShader", "+AFvOEXrKJk", PS4KernelService::gnm_embedded_vs, "libSceGnmDriver"},
    {"sceGnmInsertWaitFlipDone", "1qXLHIpROPE", PS4KernelService::gnm_wait_flip, "libSceGnmDriver"},
    {"sceGnmInsertPushMarker", "W1Etj-jlW7Y", PS4KernelService::gnm_push_marker, "libSceGnmDriver"},
    {"sceGnmInsertPopMarker", "7qZVNgEu+SY", PS4KernelService::gnm_pop_marker, "libSceGnmDriver"},
    {"sceGnmDrawInitDefaultHardwareState350", "yb2cRhagD1I", PS4KernelService::gnm_init350, "libSceGnmDriver"},
    // More command writers (shadPS4 gnmdriver.cpp): the Update* calls write the
    // same registers as their Set* counterparts, as plain register packets.
    {"sceGnmSetPsShader", "bQVd5YzCal0", PS4KernelService::gnm_ps, "libSceGnmDriver"},
    {"sceGnmUpdatePsShader", "4MgRw-bVNQU", PS4KernelService::gnm_ps, "libSceGnmDriver"},
    {"sceGnmUpdatePsShader350", "mLVL7N7BVBg", PS4KernelService::gnm_ps350, "libSceGnmDriver"},
    {"sceGnmUpdateVsShader", "V31V01UiScY", PS4KernelService::gnm_vs, "libSceGnmDriver"},
    {"sceGnmSetCsShader", "KXltnCwEJHQ", PS4KernelService::gnm_cs_plain, "libSceGnmDriver"},
    {"sceGnmDrawIndexOffset", "oYM+YzfCm2Y", PS4KernelService::gnm_draw_index_offset, "libSceGnmDriver"},
    {"sceGnmDrawIndirect", "4v+otIIdjqg", PS4KernelService::gnm_draw_indirect, "libSceGnmDriver"},
    {"sceGnmDrawIndexIndirect", "ED9-Fjr8Ta4", PS4KernelService::gnm_draw_index_indirect, "libSceGnmDriver"},
    {"sceGnmDrawIndirectMulti", "f5QQLp9rzGk", PS4KernelService::gnm_draw_indirect_multi, "libSceGnmDriver"},
    {"sceGnmDrawIndexIndirectMulti", "5q95ravnueg", PS4KernelService::gnm_draw_index_indirect_multi, "libSceGnmDriver"},
    {"sceGnmDispatchIndirect", "Z43vKp5k7r0", PS4KernelService::gnm_dispatch_indirect, "libSceGnmDriver"},
    {"sceGnmDispatchInitDefaultHardwareState", "nF6bFRUBRAU", PS4KernelService::gnm_dispatch_init, "libSceGnmDriver"},
    {"sceGnmDrawInitDefaultHardwareState", "Idffwf3yh8s", PS4KernelService::gnm_init350, "libSceGnmDriver"},
    {"sceGnmDrawInitDefaultHardwareState175", "QhnyReteJ1M", PS4KernelService::gnm_init350, "libSceGnmDriver"},
    {"sceGnmDrawInitDefaultHardwareState200", "0H2vBYbTLHI", PS4KernelService::gnm_init350, "libSceGnmDriver"},
    {"sceGnmDrawInitToDefaultContextState", "8lH54sfjfmU", PS4KernelService::gnm_context_init, "libSceGnmDriver"},
    {"sceGnmDrawInitToDefaultContextState400", "im2ZuItabu4", PS4KernelService::gnm_context_init400, "libSceGnmDriver"},
    {"sceGnmResetVgtControl", "MYRtYhojKdA", PS4KernelService::gnm_reset_vgt, "libSceGnmDriver"},
    {"sceGnmInsertSetMarker", "jiItzS6+22g", PS4KernelService::gnm_set_marker, "libSceGnmDriver"},
    {"sceGnmGetGpuCoreClockFrequency", "Fwvh++m9IQI", PS4KernelService::gnm_clock, "libSceGnmDriver"},
    // Workloads (one stream, as shadPS4) carry the frames of Unreal Engine 4;
    // compute queues retire their labels (see PS4GnmQueue::compute).
    {"sceGnmCreateWorkloadStream", "5udAm+6boVg", PS4KernelService::gnm_workload_stream, "libSceGnmDriver"},
    {"sceGnmDestroyWorkloadStream", "UtObDRQiGbs", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmBeginWorkload", "ihxrbsoSKWc", PS4KernelService::gnm_workload_begin, "libSceGnmDriver"},
    {"sceGnmEndWorkload", "Fa3x75OOLRA", PS4KernelService::gnm_workload_end, "libSceGnmDriver"},
    {"sceGnmSubmitCommandBuffersForWorkload", "jRcI8VcgTz4", PS4KernelService::gnm_submit_workload, "libSceGnmDriver"},
    {"sceGnmSubmitAndFlipCommandBuffersForWorkload", "Ga6r7H6Y0RI", PS4KernelService::gnm_submit_flip_workload, "libSceGnmDriver"},
    {"sceGnmMapComputeQueue", "29oKvKXzEZo", PS4KernelService::gnm_map_compute, "libSceGnmDriver"},
    {"sceGnmMapComputeQueueWithPriority", "A+uGq+3KFtQ", PS4KernelService::gnm_map_compute, "libSceGnmDriver"},
    {"sceGnmUnmapComputeQueue", "ArSg-TGinhk", PS4KernelService::gnm_unmap_compute, "libSceGnmDriver"},
    {"sceGnmDingDong", "bX5IbRvECXk", PS4KernelService::gnm_ding_dong, "libSceGnmDriver"},
    {"sceGnmDingDongForWorkload", "byXlqupd8cE", PS4KernelService::gnm_ding_dong, "libSceGnmDriver"},
    {"sceGnmGetOffChipTessellationBufferSize", "FFVZcCu3zWU", PS4KernelService::gnm_tessellation_offchip, "libSceGnmDriver"},
    // Command writers that fill the size the game reserved (PS4Gnm::fill).
    {"sceGnmSetLsShader", "vckdzbQ46SI", PS4KernelService::gnm_ls, "libSceGnmDriver"},
    {"sceGnmSetHsShader", "VJNjFtqiF5w", PS4KernelService::gnm_hs, "libSceGnmDriver"},
    {"sceGnmUpdateHsShader", "GNlx+y7xPdE", PS4KernelService::gnm_hs_update, "libSceGnmDriver"},
    {"sceGnmSetEsShader", "FUHG8sQ3R58", PS4KernelService::gnm_es, "libSceGnmDriver"},
    {"sceGnmSetGsShader", "UJwNuMBcUAk", PS4KernelService::gnm_gs, "libSceGnmDriver"},
    {"sceGnmUpdateGsShader", "nLM2i2+65hA", PS4KernelService::gnm_gs, "libSceGnmDriver"},
    {"sceGnmInsertPushColorMarker", "aPIZJTXC+cU", PS4KernelService::gnm_push_color_marker, "libSceGnmDriver"},
    {"sceGnmInsertSetColorMarker", "aj3L-iaFmyk", PS4KernelService::gnm_set_color_marker, "libSceGnmDriver"},
    {"sceGnmInsertDingDongMarker", "NfvOrNzy6sk", PS4KernelService::gnm_ding_dong_marker, "libSceGnmDriver"},
    {"sceGnmSetEmbeddedPsShader", "X9Omw9dwv5M", PS4KernelService::gnm_embedded_ps, "libSceGnmDriver"},
    {"sceGnmComputeWaitOnAddress", "ffrNQOshows", PS4KernelService::gnm_compute_wait_address, "libSceGnmDriver"},
    {"sceGnmComputeWaitSemaphore", "EJapNl2+pgU", PS4KernelService::gnm_compute_wait_semaphore, "libSceGnmDriver"},
    {"sceGnmDispatchIndirectOnMec", "wED4ZXCFJT0", PS4KernelService::gnm_dispatch_indirect_mec, "libSceGnmDriver"},
    // Resource registration is for the debugger, absent from retail firmware:
    // it fails there too. Garlic flushes and status queries have nothing to do.
    {"sceGnmRegisterResource", "nvEwfYAImTs", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmRegisterOwner", "ZFqKFl23aMc", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmRegisterGdsResource", "9Mv61HaMhfA", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmUnregisterResource", "k8EXkhIP+lM", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmUnregisterOwnerAndResources", "fhKwCVVj9nk", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmUnregisterAllResourcesForOwner", "yhFCnaz5daw", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmFlushGarlic", "iBt3Oe00Kvc", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmIsUserPaEnabled", "jg33rEKLfVs", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmGetGpuInfoStatus", "tZCSL5ulnB4", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmGetShaderStatus", "k7iGTvDQPLQ", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmGetNumTcaUnits", "KnldROUkWJY", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmSetGsRingSizes", "jtkqXpAOY6w", PS4KernelService::gnm_gs_rings, "libSceGnmDriver"},
    {"scePadOpen", "xk0AcarP3V4", PS4KernelService::pad_open, "libScePad"},
    {"scePadClose", "6ncge5+l5Qs", PS4KernelService::pad_close, "libScePad"},
    {"scePadRead", "q1cHNfGycLI", PS4KernelService::pad_read, "libScePad"},
    {"scePadReadState", "YndgXqQVV7c", PS4KernelService::pad_read_state, "libScePad"},
    {"scePadGetControllerInformation", "gjP9-KQzoUk", PS4KernelService::pad_information, "libScePad"},
    {"scePadGetHandle", "u1GRHp+oWoY", PS4KernelService::pad_handle, "libScePad"},
    // The Ext variants take the arguments of the plain ones (OpenExt adds a parameter, not checked).
    {"scePadOpenExt", "WFIiSfXGUq8", PS4KernelService::pad_open_ext, "libScePad"},
    {"scePadOpenExt2", "71E9e6n+2R8", PS4KernelService::pad_open_ext, "libScePad"},
    {"scePadReadExt", "QjwkT2Ycmew", PS4KernelService::pad_read, "libScePad"},
    {"scePadReadStateExt", "5Wf4q349s+Q", PS4KernelService::pad_read_state, "libScePad"},
    // libSceAudio3d: beds and objects mixed to stereo, played through AudioOut.
    {"sceAudio3dInitialize", "UmCvjSmuZIw", PS4KernelService::audio3d_initialize, "libSceAudio3d"},
    {"sceAudio3dTerminate", "WW1TS2iz5yc", PS4KernelService::audio3d_terminate, "libSceAudio3d"},
    {"sceAudio3dGetDefaultOpenParameters", "Im+jOoa5WAI", PS4KernelService::audio3d_default_parameters, "libSceAudio3d"},
    {"sceAudio3dPortOpen", "XeDDK0xJWQA", PS4KernelService::audio3d_port_open, "libSceAudio3d"},
    {"sceAudio3dPortCreate", "UHFOgVNz0kk", PS4KernelService::audio3d_port_create, "libSceAudio3d"},
    {"sceAudio3dPortClose", "OyVqOeVNtSk", PS4KernelService::audio3d_port_close, "libSceAudio3d"},
    {"sceAudio3dObjectReserve", "jO2tec4dJ2M", PS4KernelService::audio3d_object_reserve, "libSceAudio3d"},
    {"sceAudio3dObjectUnreserve", "1HXxo-+1qCw", PS4KernelService::audio3d_object_unreserve, "libSceAudio3d"},
    {"sceAudio3dObjectSetAttribute", "V1FBFpNIAzk", PS4KernelService::audio3d_object_attribute, "libSceAudio3d"},
    {"sceAudio3dObjectSetAttributes", "4uyHN9q4ZeU", PS4KernelService::audio3d_object_attributes, "libSceAudio3d"},
    {"sceAudio3dBedWrite", "9tEwE0GV0qo", PS4KernelService::audio3d_bed_write, "libSceAudio3d"},
    {"sceAudio3dBedWrite2", "xH4Q9UILL3o", PS4KernelService::audio3d_bed_write2, "libSceAudio3d"},
    {"sceAudio3dPortAdvance", "lw0qrdSjZt8", PS4KernelService::audio3d_advance, "libSceAudio3d"},
    {"sceAudio3dPortPush", "VEVhZ9qd4ZY", PS4KernelService::audio3d_push, "libSceAudio3d"},
    {"sceAudio3dPortFlush", "ZOGrxWLgQzE", PS4KernelService::audio3d_flush, "libSceAudio3d"},
    {"sceAudio3dPortGetQueueLevel", "YaaDbDwKpFM", PS4KernelService::audio3d_queue_level, "libSceAudio3d"},
    {"sceAudio3dPortGetAttributesSupported", "9ZA23Ia46Po", PS4KernelService::audio3d_attributes_supported, "libSceAudio3d"},
    {"sceAudio3dAudioOutOpen", "ucEsi62soTo", PS4KernelService::audio3d_out_open, "libSceAudio3d"},
    {"sceAudio3dAudioOutOutput", "7NYEzJ9SJbM", PS4KernelService::audio3d_out_output, "libSceAudio3d"},
    {"sceAudio3dAudioOutOutputs", "HbxYY27lK6E", PS4KernelService::audio3d_out_outputs, "libSceAudio3d"},
    {"sceAudio3dAudioOutClose", "pZlOm1aF3aA", PS4KernelService::audio3d_out_close, "libSceAudio3d"},
    // Speaker arrays, reports, port state queries and the GPU renderer: nothing to do.
    {"sceAudio3dCreateSpeakerArray", "lvWMW6vEqFU", PS4KernelService::audio3d_speaker_create, "libSceAudio3d"},
    {"sceAudio3dDeleteSpeakerArray", "8hm6YdoQgwg", PS4KernelService::audio3d_speaker_delete, "libSceAudio3d"},
    {"sceAudio3dGetSpeakerArrayMemorySize", "kEqqyDkmgdI", PS4KernelService::audio3d_speaker_size, "libSceAudio3d"},
    {"sceAudio3dGetSpeakerArrayMixCoefficients", "-R1DukFq7Dk", PS4KernelService::audio3d_speaker_mix, "libSceAudio3d"},
    {"sceAudio3dGetSpeakerArrayMixCoefficients2", "-Re+pCWvwjQ", PS4KernelService::succeed, "libSceAudio3d"},
    {"sceAudio3dPortDestroy", "Mw9mRQtWepY", PS4KernelService::succeed, "libSceAudio3d"},
    {"sceAudio3dPortFreeState", "uJ0VhGcxCTQ", PS4KernelService::succeed, "libSceAudio3d"},
    {"sceAudio3dPortGetList", "SEggctIeTcI", PS4KernelService::succeed, "libSceAudio3d"},
    {"sceAudio3dPortGetParameters", "flPcUaXVXcw", PS4KernelService::succeed, "libSceAudio3d"},
    {"sceAudio3dPortGetState", "CKHlRW2E9dA", PS4KernelService::succeed, "libSceAudio3d"},
    {"sceAudio3dPortGetStatus", "iRX6GJs9tvE", PS4KernelService::succeed, "libSceAudio3d"},
    {"sceAudio3dPortQueryDebug", "-pzYDZozm+M", PS4KernelService::succeed, "libSceAudio3d"},
    {"sceAudio3dPortSetAttribute", "Yq9bfUQ0uJg", PS4KernelService::succeed, "libSceAudio3d"},
    {"sceAudio3dReportRegisterHandler", "QfNXBrKZeI0", PS4KernelService::succeed, "libSceAudio3d"},
    {"sceAudio3dReportUnregisterHandler", "psv2gbihC1A", PS4KernelService::succeed, "libSceAudio3d"},
    {"sceAudio3dSetGpuRenderer", "yEYXcbAGK14", PS4KernelService::succeed, "libSceAudio3d"},
    {"sceAudio3dStrError", "Aacl5qkRU6U", PS4KernelService::succeed, "libSceAudio3d"},
    {"sceAvPlayerInit", "aS66RI0gGgo", PS4KernelService::avplayer_init, "libSceAvPlayer"},
    {"sceAvPlayerInitEx", "o9eWRkSL+M4", PS4KernelService::avplayer_init_ex, "libSceAvPlayer"},
    {"sceNgs2SystemCreate", "koBbCMvOKWw", PS4KernelService::ngs2_system_create, "libSceNgs2"},
    {"sceNgs2SystemCreateWithAllocator", "mPYgU4oYpuY", PS4KernelService::ngs2_system_create, "libSceNgs2"},
    {"sceNgs2RackCreate", "cLV4aiT9JpA", PS4KernelService::ngs2_rack_create, "libSceNgs2"},
    {"sceNgs2RackCreateWithAllocator", "U546k6orxQo", PS4KernelService::ngs2_rack_create, "libSceNgs2"},
    {"sceNgs2RackGetVoiceHandle", "MwmHz8pAdAo", PS4KernelService::ngs2_voice_handle, "libSceNgs2"},
    {"sceNgs2SystemQueryBufferSize", "pgFAiLR5qT4", PS4KernelService::ngs2_system_query, "libSceNgs2"},
    {"sceNgs2RackQueryBufferSize", "0eFLVCfWVds", PS4KernelService::ngs2_rack_query, "libSceNgs2"},
    {"sceNgs2SystemResetOption", "AQkj7C0f3PY", PS4KernelService::ngs2_reset_option, "libSceNgs2"},
    {"sceNgs2SystemRender", "i0VnXM-C9fc", PS4KernelService::ngs2_render, "libSceNgs2"},
    {"sceNgs2VoiceGetState", "-TOuuAQ-buE", PS4KernelService::ngs2_info, "libSceNgs2"},
    {"sceNgs2SystemGetInfo", "vU7TQ62pItw", PS4KernelService::ngs2_info, "libSceNgs2"},
    {"sceNgs2RackGetInfo", "M4LYATRhRUE", PS4KernelService::ngs2_info, "libSceNgs2"},
    {"sceNgs2VoiceGetStateFlags", "rEh728kXk3w", PS4KernelService::ngs2_state_flags, "libSceNgs2"},
    {"sceSystemServiceParamGetString", "SsC-m-S9JTA", PS4KernelService::system_param_string, "libSceSystemService"},
    {"sceAppContentTemporaryDataMount", "7bOLX66Iz-U", PS4KernelService::app_temp_mount1, "libSceAppContent"},
    {"sceUserServiceInitialize", "j3YMu1MVNNo", PS4KernelService::user_initialize, "libSceUserService"},
    {"sceUserServiceTerminate", "bwFjS+bX9mA", PS4KernelService::user_terminate, "libSceUserService"},
    {"sceUserServiceGetInitialUser", "CdWp0oHWGr0", PS4KernelService::user_initial, "libSceUserService"},
    {"sceUserServiceGetLoginUserIdList", "fPhymKNvK-A", PS4KernelService::user_login_list, "libSceUserService"},
    {"sceUserServiceGetEvent", "yH17Q6NWtVg", PS4KernelService::user_event, "libSceUserService"},
    {"sceUserServiceGetUserName", "1xxcMiGu2fo", PS4KernelService::user_name, "libSceUserService"},
    // GetForegroundUser(userId*): the user the game started with.
    {"sceUserServiceGetForegroundUser", "eNb53LQJmIM", PS4KernelService::user_initial, "libSceUserService"},
    {"sceUserServiceGetUserColor", "lUoqwTQu4Go", PS4KernelService::user_color, "libSceUserService"},
    {"sceVideoOutOpen", "Up36PTk687E", PS4KernelService::video_open, "libSceVideoOut"},
    {"sceVideoOutClose", "uquVH4-Du78", PS4KernelService::video_close, "libSceVideoOut"},
    {"sceVideoOutSetBufferAttribute", "i6-sR91Wt-4", PS4KernelService::video_attribute, "libSceVideoOut"},
    {"sceVideoOutRegisterBuffers", "w3BY+tAEiQY", PS4KernelService::video_register, "libSceVideoOut"},
    {"sceVideoOutUnregisterBuffers", "N5KDtkIjjJ4", PS4KernelService::video_unregister, "libSceVideoOut"},
    {"sceVideoOutSubmitFlip", "U46NwOiJpys", PS4KernelService::video_submit, "libSceVideoOut"},
    {"sceVideoOutIsFlipPending", "zgXifHT9ErY", PS4KernelService::video_pending, "libSceVideoOut"},
    {"sceVideoOutGetFlipStatus", "SbU3dwp80lQ", PS4KernelService::video_flip_status, "libSceVideoOut"},
    {"sceVideoOutGetVblankStatus", "1FZBKy8HeNU", PS4KernelService::video_vblank_status, "libSceVideoOut"},
    {"sceVideoOutAddFlipEvent", "HXzjK9yI30k", PS4KernelService::video_add_flip, "libSceVideoOut"},
    {"sceVideoOutAddVblankEvent", "Xru92wHJRmg", PS4KernelService::video_add_vblank, "libSceVideoOut"},
    {"sceVideoOutDeleteFlipEvent", "-Ozn0F1AFRg", PS4KernelService::video_delete_flip, "libSceVideoOut"},
    {"sceVideoOutDeleteVblankEvent", "oNOQn3knW6s", PS4KernelService::video_delete_vblank, "libSceVideoOut"},
    {"sceVideoOutGetEventId", "U2JJtSqNKZI", PS4KernelService::video_event_id, "libSceVideoOut"},
    {"sceVideoOutGetEventData", "rWUTcKdkUzQ", PS4KernelService::video_event_data, "libSceVideoOut"},
    {"sceVideoOutGetEventCount", "Mt4QHHkxkOc", PS4KernelService::video_event_count, "libSceVideoOut"},
    {"sceVideoOutGetResolutionStatus", "6kPnj51T62Y", PS4KernelService::video_resolution, "libSceVideoOut"},
    // Alternate NIDs of the same functions (the Sys variants, and a second vblank-status NID).
    {"sceVideoOutSysGetResolutionStatus", "8XGijEoThE0", PS4KernelService::video_resolution, "libSceVideoOut"},
    {"sceVideoOutSysAddVblankEvent", "Ek+VR4lcJQI", PS4KernelService::video_add_vblank, "libSceVideoOut"},
    {"sceVideoOutGetVblankStatus", "d1AjT2uZJn0", PS4KernelService::video_vblank_status, "libSceVideoOut"},
    // Flips follow the host display; a requested rate changes nothing.
    {"sceVideoOutSetFlipRate", "CBiu4mCE1DA", PS4KernelService::video_flip_rate, "libSceVideoOut"},
    // Memory (shadPS4 kernel/memory.cpp).
    {"sceKernelGetDirectMemorySize", "pO96TwzOm5E", PS4KernelService::direct_size},
    {"sceKernelAllocateDirectMemory", "rTXw65xmLIA", PS4KernelService::direct_allocate},
    {"sceKernelReleaseDirectMemory", "MBuItvba6z8", PS4KernelService::direct_release},
    {"sceKernelMapDirectMemory", "L-Q3LEjIbgA", PS4KernelService::direct_map},
    {"sceKernelMapDirectMemory2", "BQQniolj9tQ", PS4KernelService::direct_map2},
    {"sceKernelMapNamedFlexibleMemory", "mL8NDH86iQI", PS4KernelService::flexible_map},
    {"sceKernelMapFlexibleMemory", "IWIBBdTHit4", PS4KernelService::flexible_map_unnamed},
    {"sceKernelReleaseFlexibleMemory", "teiItL2boFw", PS4KernelService::flexible_release},
    {"sceKernelAvailableDirectMemorySize", "C0f7TJcbfac", PS4KernelService::direct_available},
    {"sceKernelAllocateMainDirectMemory", "B+vc2AO2Zrc", PS4KernelService::direct_allocate_main},
    {"sceKernelCheckedReleaseDirectMemory", "hwVSPCmp5tM", PS4KernelService::direct_release},
    {"sceKernelVirtualQuery", "rVjRvHJ0X6c", PS4KernelService::virtual_query},
    {"sceKernelReserveVirtualRange", "7oxv3PPCumo", PS4KernelService::reserve_range},
    {"sceKernelMtypeprotect", "9bfdLIyuwCY", PS4KernelService::mtype_protect},
    {"sceKernelDirectMemoryQuery", "BHouLQzh0X0", PS4KernelService::direct_query},
    {"sceKernelBatchMap", "2SKEx6bSq-4", PS4KernelService::batch_map},
    {"sceKernelBatchMap2", "kBJzF8x4SyE", PS4KernelService::batch_map2},
    // The name (seventh argument) only labels the range.
    {"sceKernelMapNamedDirectMemory", "NcaWUxfMNIQ", PS4KernelService::direct_map},
    {"sceKernelSetVirtualRangeName", "DGMG3JshrZU", PS4KernelService::succeed},
    {"sceKernelQueryMemoryProtection", "WFcfL2lzido", PS4KernelService::query_protection},
    {"sceKernelGetCompiledSdkVersion", "WB66evu8bsU", PS4KernelService::sdk_version},
    {"sceKernelGetSystemSwVersion", "Mv1zUObHvXI", PS4KernelService::system_version},
    {"mmap", "BPE9s9vQQXo", PS4KernelService::posix_mmap, "libkernel", true},
    {"sceLibcHeapGetTraceInfo", "NWtTN10cJzE", PS4KernelService::heap_trace_info, "libSceLibcInternalExt",
     false, false, 0, nullptr, 0, "libSceLibcInternal"},
    {"sceSystemServiceParamGetInt", "fZo48un7LK4", PS4KernelService::system_param_int, "libSceSystemService"},
    {"sceSystemServiceGetStatus", "rPo6tV8D9bM", PS4KernelService::system_status, "libSceSystemService"},
    {"sceSystemServiceLoadExec", "JoBqSQt1yyA", PS4KernelService::load_exec, "libSceSystemService", false, true},
    {"sceSystemServiceReceiveEvent", "656LMQSrg6U", PS4KernelService::system_event, "libSceSystemService"},
    {"sceSystemServiceHideSplashScreen", "Vo5V8KAwCmk", PS4KernelService::succeed, "libSceSystemService"},
    // Save data (shadPS4 libraries/save_data): one directory at a time.
    {"sceSaveDataInitialize3", "TywrFKCoLGY", PS4KernelService::save_init, "libSceSaveData"},
    {"sceSaveDataTerminate", "yKDy8S5yLA0", PS4KernelService::save_term, "libSceSaveData"},
    {"sceSaveDataMount2", "0z45PIH+SNI", PS4KernelService::save_mount2, "libSceSaveData"},
    {"sceSaveDataUmount", "BMR4F-Uek3E", PS4KernelService::save_umount, "libSceSaveData"},
    {"sceSaveDataMount", "32HQAQdwM2o", PS4KernelService::save_mount1, "libSceSaveData"},
    {"sceSaveDataUmount2", "uW4vfTwMQVo", PS4KernelService::save_umount2, "libSceSaveData"},
    {"sceSaveDataDirNameSearch", "dyIhnXq-0SM", PS4KernelService::save_search, "libSceSaveData"},
    {"sceSaveDataSetParam", "85zul--eGXs", PS4KernelService::save_set_param, "libSceSaveData"},
    {"sceSaveDataGetParam", "XgvSuIdnMlw", PS4KernelService::save_get_param, "libSceSaveData"},
    {"sceSaveDataSaveIcon", "c88Yy54Mx0w", PS4KernelService::save_save_icon, "libSceSaveData"},
    {"sceSaveDataLoadIcon", "cGjO3wM3V28", PS4KernelService::save_load_icon, "libSceSaveData"},
    {"sceSaveDataDelete", "S1GkePI17zQ", PS4KernelService::save_delete, "libSceSaveData"},
    {"sceSaveDataGetMountInfo", "65VH0Qaaz6s", PS4KernelService::save_mount_info, "libSceSaveData"},
    {"sceSaveDataSetupSaveDataMemory", "v7AAAMo0Lz4", PS4KernelService::save_memory_setup, "libSceSaveData"},
    {"sceSaveDataGetSaveDataMemory", "7Bt5pBC-Aco", PS4KernelService::save_memory_get, "libSceSaveData"},
    {"sceSaveDataSetSaveDataMemory", "h3YURzXGSVQ", PS4KernelService::save_memory_set, "libSceSaveData"},
    {"sceAjmInitialize", "dl+4eHSzUu4", PS4KernelService::ajm_initialize, "libSceAjm"},
    {"sceAjmFinalize", "MHur6qCsUus", PS4KernelService::ajm_finalize, "libSceAjm"},
    {"sceAjmModuleRegister", "Q3dyFuwGn64", PS4KernelService::ajm_module_register, "libSceAjm"},
    {"sceAjmModuleUnregister", "Wi7DtlLV+KI", PS4KernelService::ajm_module_unregister, "libSceAjm"},
    {"sceAjmInstanceCreate", "AxoDrINp4J8", PS4KernelService::ajm_instance_create, "libSceAjm"},
    {"sceAjmInstanceDestroy", "RbLbuKv8zho", PS4KernelService::ajm_instance_destroy, "libSceAjm"},
    {"sceAjmBatchJobControlBufferRa", "dmDybN--Fn8", PS4KernelService::ajm_job_control, "libSceAjm"},
    {"sceAjmBatchJobRunBufferRa", "ElslOCpOIns", PS4KernelService::ajm_job_run, "libSceAjm"},
    {"sceAjmBatchStartBuffer", "fFFkk0xfGWs", PS4KernelService::ajm_batch_start, "libSceAjm"},
    {"sceAjmBatchWait", "-qLsfDAywIY", PS4KernelService::ajm_batch_wait, "libSceAjm"},
    {"sceAjmBatchJobRunSplitBufferRa", "7jdAXK+2fMo", PS4KernelService::ajm_job_split, "libSceAjm"},
    {"sceAjmBatchJobInlineBuffer", "stlghnic3Jc", PS4KernelService::ajm_job_inline, "libSceAjm"},
    {"sceAjmInstanceCodecType", "diXjQNiMu-s", PS4KernelService::ajm_codec_type, "libSceAjm"},
    {"sceAjmDecMp3ParseFrame", "eDFeTyi+G3Y", PS4KernelService::ajm_mp3_parse, "libSceAjm"},
    // Batches run at once: nothing to cancel; AJM sees all of guest memory.
    {"sceAjmBatchCancel", "NVDXiUesSbA", PS4KernelService::succeed, "libSceAjm"},
    {"sceAjmBatchErrorDump", "WfAiBW8Wcek", PS4KernelService::succeed, "libSceAjm"},
    {"sceAjmMemoryRegister", "bkRHEYG6lEM", PS4KernelService::succeed, "libSceAjm"},
    {"sceAjmMemoryUnregister", "pIpGiaYkHkM", PS4KernelService::succeed, "libSceAjm"},
    {"sceSaveDataSetupSaveDataMemory2", "oQySEUfgXRA", PS4KernelService::save_memory_setup2, "libSceSaveData"},
    {"sceSaveDataGetSaveDataMemory2", "QwOO7vegnV8", PS4KernelService::save_memory_get2, "libSceSaveData"},
    {"sceSaveDataSetSaveDataMemory2", "cduy9v4YmT4", PS4KernelService::save_memory_set2, "libSceSaveData"},
    {"sceSaveDataInitialize", "ZkZhskCPXFw", PS4KernelService::save_init, "libSceSaveData"},
    {"sceSaveDataInitialize2", "l1NmDeDpNGU", PS4KernelService::save_init, "libSceSaveData"},
    {"sceSaveDataGetEventResult", "j8xKtiFj0SY", PS4KernelService::save_event, "libSceSaveData"},
    {"sceSaveDataCheckBackupData", "RQOqDbk3bSU", PS4KernelService::save_no_backup, "libSceSaveData"},
    {"sceSaveDataRestoreBackupData", "lU9YRFsgwSU", PS4KernelService::save_no_backup, "libSceSaveData"},
    {"sceSaveDataRegisterEventCallback", "hsKd5c21sQc", PS4KernelService::succeed, "libSceSaveData"},
    {"sceSaveDataGetProgress", "ANmSWUiyyGQ", PS4KernelService::save_progress, "libSceSaveData"},
    {"sceSaveDataClearProgress", "Wz-4JZfeO9g", PS4KernelService::succeed, "libSceSaveData"},
    // The save dialog has no screen: it finishes at once, answered OK/Yes.
    {"sceSaveDataDialogInitialize", "s9e3+YpRnzw", PS4KernelService::save_dialog_init, "libSceSaveDataDialog"},
    {"sceSaveDataDialogOpen", "4tPhsP6FpDI", PS4KernelService::save_dialog_open, "libSceSaveDataDialog"},
    {"sceSaveDataDialogUpdateStatus", "KK3Bdg1RWK0", PS4KernelService::save_dialog_update, "libSceSaveDataDialog"},
    {"sceSaveDataDialogGetStatus", "ERKzksauAJA", PS4KernelService::save_dialog_update, "libSceSaveDataDialog"},
    {"sceSaveDataDialogIsReadyToDisplay", "en7gNVnh878", PS4KernelService::answer_true, "libSceSaveDataDialog"},
    {"sceSaveDataDialogGetResult", "yEiJ-qqr6Cg", PS4KernelService::save_dialog_result, "libSceSaveDataDialog"},
    {"sceSaveDataDialogTerminate", "YuH2FA7azqQ", PS4KernelService::save_dialog_term, "libSceSaveDataDialog"},
    // PSN: always signed out, so games take their offline path (shadPS4 np_manager).
    {"sceNpGetState", "eQH7nWPcAgc", PS4KernelService::np_state, "libSceNpManager"},
    {"sceNpGetOnlineId", "XDncXQIJUSk", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpGetNpId", "p-o74CnoNzY", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpGetAccountId", "a8R9-75u4iM", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpGetAccountIdA", "rbknaUjpqWo", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpCheckNpAvailability", "2rsFmlGWleQ", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpCheckNpAvailabilityA", "8Z2Jc5GvGDI", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpCheckPlus", "r6MyYJkryz8", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpCreateRequest", "GpLQDNKICac", PS4KernelService::np_create_request, "libSceNpManager"},
    // The account is signed out: what needs it answers so, its outputs untouched.
    {"sceNpCheckNpReachability", "KfGZg2y73oM", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpGetAccountCountry", "Ghz9iWDUtC4", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpGetAccountCountryA", "JT+t00a3TxA", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpGetAccountDateOfBirth", "8VBTeRf1ZwI", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpGetAccountDateOfBirthA", "q3M7XzBKC3s", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpGetAccountLanguage", "KZ1Mj9yEGYc", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpGetAccountLanguageA", "TPMbgIxvog0", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpGetParentalControlInfo", "ilwLM4zOmu4", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpGetNpReachabilityState", "e-ZuhGEoeC4", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpHasSignedUp", "Oad3rvY-NJQ", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpIsPlusMember", "Ybu6AxV6S0o", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpGetUserIdByAccountId", "VgYczPGB5ss", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpGetUserIdByOnlineId", "F6E4ycq9Dbg", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpGetGamePresenceStatus", "IPb1hd1wAGc", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpGetGamePresenceStatusA", "oPO9U42YpgI", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpPollAsync", "uqcPJLWL08M", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpWaitAsync", "jyi5p9XWUSs", PS4KernelService::np_signed_out, "libSceNpManager"},
    {"sceNpCreateAsyncRequest", "eiqMCt9UshI", PS4KernelService::np_create_request, "libSceNpManager"},
    {"sceNpDeleteRequest", "S7QTn72PrDw", PS4KernelService::succeed, "libSceNpManager"},
    // Application content: the add-ons the host lists, a full (not trial) game, /temp0.
    {"sceAppContentInitialize", "R9lA82OraNs", PS4KernelService::app_init, "libSceAppContent", false, false, 0, nullptr, 0, "libSceAppContentUtil"},
    {"sceAppContentGetAddcontInfoList", "xnd8BJzAxmk", PS4KernelService::app_addcont_list, "libSceAppContent", false, false, 0, nullptr, 0, "libSceAppContentUtil"},
    {"sceAppContentGetAddcontInfo", "m47juOmH0VE", PS4KernelService::app_addcont_info, "libSceAppContent", false, false, 0, nullptr, 0, "libSceAppContentUtil"},
    {"sceAppContentAddcontMount", "VANhIWcqYak", PS4KernelService::app_addcont_mount, "libSceAppContent", false, false, 0, nullptr, 0, "libSceAppContentUtil"},
    {"sceAppContentAddcontUnmount", "3rHWaV-1KC4", PS4KernelService::app_addcont_unmount, "libSceAppContent", false, false, 0, nullptr, 0, "libSceAppContentUtil"},
    {"sceAppContentAppParamGetInt", "99b82IKXpH4", PS4KernelService::app_param_int, "libSceAppContent", false, false, 0, nullptr, 0, "libSceAppContentUtil"},
    {"sceAppContentTemporaryDataMount2", "buYbeLOGWmA", PS4KernelService::app_temp_mount, "libSceAppContent", false, false, 0, nullptr, 0, "libSceAppContentUtil"},
    {"sceAppContentTemporaryDataUnmount", "bcolXMmp6qQ", PS4KernelService::succeed, "libSceAppContent", false, false, 0, nullptr, 0, "libSceAppContentUtil"},
    // Real-time clock: ticks are microseconds since 0001-01-01 00:00 UTC.
    {"sceRtcGetCurrentTick", "18B2NS1y9UU", PS4KernelService::rtc_current_tick, "libSceRtc"},
    {"sceRtcGetCurrentNetworkTick", "zO9UL3qIINQ", PS4KernelService::rtc_current_tick, "libSceRtc"},
    {"sceRtcGetCurrentClock", "8lfvnRMqwEM", PS4KernelService::rtc_current_clock, "libSceRtc"},
    {"sceRtcGetCurrentClockLocalTime", "ZPD1YOKI+Kw", PS4KernelService::rtc_current_local, "libSceRtc"},
    {"sceRtcGetTick", "8w-H19ip48I", PS4KernelService::rtc_get_tick, "libSceRtc"},
    {"sceRtcSetTick", "ueega6v3GUw", PS4KernelService::rtc_set_tick, "libSceRtc"},
    {"sceRtcGetTickResolution", "jMNwqYr4R-k", PS4KernelService::rtc_resolution, "libSceRtc"},
    {"sceRtcConvertUtcToLocalTime", "M1TvFst-jrM", PS4KernelService::rtc_utc_to_local, "libSceRtc"},
    {"sceSystemServiceGetDisplaySafeAreaInfo", "1n37q1Bvc5Y", PS4KernelService::safe_area, "libSceSystemService"},
    // Trophies: valid context and handle IDs, unlocks accepted (nothing shown).
    {"sceNpTrophyCreateContext", "XbkjbobZlCY", PS4KernelService::trophy_create_context, "libSceNpTrophy"},
    {"sceNpTrophyCreateHandle", "q7U6tEAQf7c", PS4KernelService::trophy_create_handle, "libSceNpTrophy"},
    {"sceNpTrophyRegisterContext", "TJCAxto9SEU", PS4KernelService::succeed, "libSceNpTrophy"},
    {"sceNpTrophyUnlockTrophy", "28xmRUFao68", PS4KernelService::trophy_unlock, "libSceNpTrophy"},
    // No trophy data: every query answers zero trophies, nothing unlocked.
    {"sceNpTrophyGetGameInfo", "YYP3f2W09og", PS4KernelService::trophy_game_info, "libSceNpTrophy"},
    {"sceNpTrophyGetGroupInfo", "wTUwGfspKic", PS4KernelService::trophy_group_info, "libSceNpTrophy"},
    {"sceNpTrophyGetTrophyInfo", "qqUVGDgQBm0", PS4KernelService::trophy_group_info, "libSceNpTrophy"},
    // No trophy icons (the trophy pack is not read): as a title without them.
    {"sceNpTrophyGetGameIcon", "HLwz1fRIycA", PS4KernelService::trophy_no_icon, "libSceNpTrophy"},
    {"sceNpTrophyGetGroupIcon", "w4uMPmErD4I", PS4KernelService::trophy_no_icon, "libSceNpTrophy"},
    {"sceNpTrophyGetTrophyIcon", "eBL+l6HG9xk", PS4KernelService::trophy_no_icon, "libSceNpTrophy"},
    {"sceNpTrophyGetTrophyUnlockState", "LHuSmO3SLd8", PS4KernelService::trophy_unlock_state, "libSceNpTrophy"},
    {"sceNpTrophyDestroyContext", "E1Wrwd07Lr8", PS4KernelService::succeed, "libSceNpTrophy"},
    {"sceNpTrophyDestroyHandle", "GNcF4oidY0Y", PS4KernelService::succeed, "libSceNpTrophy"},
    {"sceNpTrophyAbortHandle", "aTnHs7W-9Uk", PS4KernelService::succeed, "libSceNpTrophy"},
    {"sceNpTrophyShowTrophyList", "d9jpdPz5f-8", PS4KernelService::succeed, "libSceNpTrophy"},
    {"sceNpTrophyCaptureScreenshot", "cqGkYAN-gRw", PS4KernelService::succeed, "libSceNpTrophy"},
    {"sceRtcGetTime_t", "BtqmpTRXHgk", PS4KernelService::rtc_time_t, "libSceRtc"},
    {"sceRtcTickAddTicks", "AqVMssr52Rc", PS4KernelService::rtc_add_micro, "libSceRtc"},
    {"sceRtcTickAddMicroseconds", "XPIiw58C+GM", PS4KernelService::rtc_add_micro, "libSceRtc"},
    {"sceRtcTickAddSeconds", "07O525HgICs", PS4KernelService::rtc_add_seconds, "libSceRtc"},
    {"sceRtcTickAddMinutes", "mn-tf4QiFzk", PS4KernelService::rtc_add_minutes, "libSceRtc"},
    {"sceRtcTickAddHours", "MDc5cd8HfCA", PS4KernelService::rtc_add_hours, "libSceRtc"},
    {"sceRtcTickAddDays", "NR1J0N7L2xY", PS4KernelService::rtc_add_days, "libSceRtc"},
    {"sceRtcTickAddWeeks", "gI4t194c2W8", PS4KernelService::rtc_add_weeks, "libSceRtc"},
    {"sceRtcTickAddMonths", "CL6y9q-XbuQ", PS4KernelService::rtc_add_months, "libSceRtc"},
    {"sceRtcTickAddYears", "-5y2uJ62qS8", PS4KernelService::rtc_add_years, "libSceRtc"},
    {"sceRtcCompareTick", "fNaZ4DbzHAE", PS4KernelService::rtc_compare, "libSceRtc"},
    {"sceRtcCheckValid", "lPEBYdVX0XQ", PS4KernelService::rtc_check_valid, "libSceRtc"},
    {"sceRtcGetDayOfWeek", "CyIK-i4XdgQ", PS4KernelService::rtc_day_of_week, "libSceRtc"},
    {"sceRtcGetDaysInMonth", "3O7Ln8AqJ1o", PS4KernelService::rtc_days_in_month, "libSceRtc"},
    {"sceRtcIsLeapYear", "Ug8pCwQvh0c", PS4KernelService::rtc_leap_year, "libSceRtc"},
    {"sceRtcConvertLocalTimeToUtc", "8Yr143yEnRo", PS4KernelService::rtc_local_to_utc, "libSceRtc"},
    {"sceRtcSetTime_t", "bDEVVP4bTjQ", PS4KernelService::rtc_set_time_t, "libSceRtc"},
    {"sceRtcGetWin32FileTime", "jfRO0uTjtzA", PS4KernelService::rtc_get_filetime, "libSceRtc"},
    {"sceRtcSetWin32FileTime", "n5JiAJXsbcs", PS4KernelService::rtc_set_filetime, "libSceRtc"},
    {"sceRtcFormatRFC3339", "WJ3rqFwymew", PS4KernelService::rtc_format_3339, "libSceRtc"},
    {"sceRtcFormatRFC3339Precise", "lja0nNPWojg", PS4KernelService::rtc_format_3339, "libSceRtc"},
    {"sceRtcFormatRFC3339LocalTime", "DwuHIlLGW8I", PS4KernelService::rtc_format_3339_local, "libSceRtc"},
    {"sceRtcFormatRFC3339PreciseLocalTime", "tOZ6fwwHZOA", PS4KernelService::rtc_format_3339_local, "libSceRtc"},
    {"sceRtcFormatRFC2822", "eiuobaF-hK4", PS4KernelService::rtc_format_2822, "libSceRtc"},
    {"sceRtcFormatRFC2822LocalTime", "AxHBk3eat04", PS4KernelService::rtc_format_2822_local, "libSceRtc"},
    {"sceRtcGetDosTime", "E7AR4o7Ny7E", PS4KernelService::rtc_get_dos, "libSceRtc"},
    {"sceRtcSetDosTime", "aYPCd1cChyg", PS4KernelService::rtc_set_dos, "libSceRtc"},
    {"sceRtcParseRFC3339", "99bMGglFW3I", PS4KernelService::rtc_parse_3339, "libSceRtc"},
    {"sceRtcParseDateTime", "NxEI1KByvCI", PS4KernelService::rtc_parse_any, "libSceRtc"},
    {"sceRtcGetCurrentRawNetworkTick", "HWxHOdbM-Pg", PS4KernelService::rtc_current_tick, "libSceRtc"},
    {"sceRtcGetCurrentAdNetworkTick", "LN3Zcb72Q0c", PS4KernelService::rtc_current_tick, "libSceRtc"},
    {"sceRtcGetCurrentDebugNetworkTick", "Ot1DE3gif84", PS4KernelService::rtc_current_tick, "libSceRtc"},
    {"sceCoredumpRegisterCoredumpHandler", "8zLSfEfW5AU", PS4KernelService::succeed, "libSceCoredump", false, false, 0, nullptr, 0, "libkernel"},
    // Message and error dialogs have no screen: they finish at once, answered
    // OK/Yes, so a game waiting for FINISHED goes on.
    {"sceMsgDialogInitialize", "lDqxaY1UbEo", PS4KernelService::msg_init, "libSceMsgDialog"},
    {"sceMsgDialogOpen", "b06Hh0DPEaE", PS4KernelService::msg_open, "libSceMsgDialog"},
    {"sceMsgDialogUpdateStatus", "6fIC3XKt2k0", PS4KernelService::msg_status, "libSceMsgDialog"},
    {"sceMsgDialogGetStatus", "CWVW78Qc3fI", PS4KernelService::msg_status, "libSceMsgDialog"},
    {"sceMsgDialogGetResult", "Lr8ovHH9l6A", PS4KernelService::msg_result, "libSceMsgDialog"},
    {"sceMsgDialogClose", "HTrcDKlFKuM", PS4KernelService::msg_close, "libSceMsgDialog"},
    {"sceMsgDialogTerminate", "ePw-kqZmelo", PS4KernelService::msg_term, "libSceMsgDialog"},
    // Touch pad gestures: no recognizer events (CoD updates and polls them
    // every frame). Invitation and profile dialogs are never running (status 0).
    {"sceSystemGestureOpen", "qpo-mEOwje0", PS4KernelService::succeed, "libSceSystemGesture"},
    {"sceSystemGestureInitializePrimitiveTouchRecognizer", "3pcAvmwKCvM", PS4KernelService::succeed, "libSceSystemGesture"},
    {"sceSystemGestureCreateTouchRecognizer", "FWF8zkhr854", PS4KernelService::succeed, "libSceSystemGesture"},
    {"sceSystemGestureUpdatePrimitiveTouchRecognizer", "GgFMb22sbbI", PS4KernelService::succeed, "libSceSystemGesture"},
    {"sceSystemGestureUpdateTouchRecognizer", "j4h82CQWENo", PS4KernelService::succeed, "libSceSystemGesture"},
    {"sceSystemGestureGetTouchEventsCount", "h8uongcBNVs", PS4KernelService::succeed, "libSceSystemGesture"},
    {"sceInvitationDialogUpdateStatus", "9+g9iOq+7kg", PS4KernelService::succeed, "libSceInvitationDialog"},
    {"sceNpProfileDialogUpdateStatus", "haVZE9FgKqE", PS4KernelService::succeed, "libSceNpProfileDialog"},
    // Space for temporary and download data (CoD asks at boot; unanswered,
    // it read whatever the stack held): 4 GiB.
    {"sceAppContentTemporaryDataGetAvailableSpaceKb", "SaKib2Ug0yI", PS4KernelService::app_content_space, "libSceAppContent", false, false, 0, nullptr, 0, "libSceAppContentUtil"},
    {"sceAppContentDownloadDataGetAvailableSpaceKb", "Gl6w5i0JokY", PS4KernelService::app_content_space, "libSceAppContent", false, false, 0, nullptr, 0, "libSceAppContentUtil"},
    // A fixed, locally administered MAC address, and its text form.
    {"sceNetGetMacAddress", "6Oc0bLsIYe0", PS4KernelService::net_mac_address, "libSceNet"},
    {"sceNetEtherNtostr", "v6M4txecCuo", PS4KernelService::net_ether_ntostr, "libSceNet"},
    // Online and sharing services that only need to start: no effect here.
    {"sceGameLiveStreamingInitialize", "kvYEw2lBndk", PS4KernelService::succeed, "libSceGameLiveStreaming"},
    {"sceGameLiveStreamingEnableLiveStreaming", "dWM80AX39o4", PS4KernelService::succeed, "libSceGameLiveStreaming"},
    {"scePlayGoPrefetch", "-Q1-u1a7p0g", PS4KernelService::succeed, "libScePlayGo"},
    {"sceContentExportInit", "FzEWeYnAFlI", PS4KernelService::succeed, "libSceContentExport"},
    {"sceNpPartyInitialize", "lhYCTQmBkds", PS4KernelService::succeed, "libSceNpParty"},
    // Call of Duty: Modern Warfare Remastered reads its party members once at start.
    {"sceNpPartyGetMembers", "T2UOKf00ZN0", PS4KernelService::np_party_members, "libSceNpParty"},
    {"sceNpPartyGetState", "aEzKdJzATZ0", PS4KernelService::np_party_state, "libSceNpParty"},
    {"sceNpPartyRegisterHandler", "kA88gbv71ao", PS4KernelService::succeed, "libSceNpParty"},
    {"sceSharePlayInitialize", "isruqthpYcw", PS4KernelService::succeed, "libSceSharePlay"},
    {"sceSharePlaySetProhibition", "co2NCj--pnc", PS4KernelService::succeed, "libSceSharePlay"},
    {"sceErrorDialogInitialize", "I88KChlynSs", PS4KernelService::error_init, "libSceErrorDialog"},
    {"sceErrorDialogOpen", "M2ZF-ClLhgY", PS4KernelService::error_open, "libSceErrorDialog"},
    {"sceErrorDialogUpdateStatus", "WWiGuh9XfgQ", PS4KernelService::error_status, "libSceErrorDialog"},
    {"sceErrorDialogGetStatus", "t2FvHRXzgqk", PS4KernelService::error_status, "libSceErrorDialog"},
    {"sceErrorDialogClose", "ekXHb1kDBl0", PS4KernelService::error_close, "libSceErrorDialog"},
    {"sceErrorDialogTerminate", "9XAxK2PMwk8", PS4KernelService::error_term, "libSceErrorDialog"},
    // Networking: never connected, so games take their offline path.
    {"sceNetCtlInit", "gky0+oaNM4k", PS4KernelService::succeed, "libSceNetCtl"},
    {"sceNetCtlGetState", "uBPlr0lbuiI", PS4KernelService::netctl_state, "libSceNetCtl"},
    {"sceNetCtlGetInfo", "obuxdTiwkF8", PS4KernelService::netctl_info, "libSceNetCtl"},
    {"sceNetCtlRegisterCallback", "UJ+Z7Q+4ck0", PS4KernelService::netctl_callback, "libSceNetCtl"},
    {"sceNetCtlCheckCallback", "iQw3iQPhvUQ", PS4KernelService::succeed, "libSceNetCtl"},
    // IPv6 variants: disconnected too.
    {"sceNetCtlGetStateV6", "+lxqIKeU9UY", PS4KernelService::netctl_state, "libSceNetCtl"},
    {"sceNetCtlGetInfoV6", "Jy1EO5GdlcM", PS4KernelService::netctl_info, "libSceNetCtl"},
    {"sceNetCtlGetResultV6", "H5yARg37U5g", PS4KernelService::netctl_info, "libSceNetCtl"},
    {"sceNetCtlGetNatInfo", "JO4yuTuMoKI", PS4KernelService::netctl_info, "libSceNetCtl"},
    {"sceNetCtlRegisterCallbackV6", "1NE9OWdBIww", PS4KernelService::netctl_callback, "libSceNetCtl"},
    {"sceNetCtlUnregisterCallback", "Rqm2OnZMCz0", PS4KernelService::succeed, "libSceNetCtl"},
    {"sceNetCtlUnregisterCallbackV6", "hIUVeUNxAwc", PS4KernelService::succeed, "libSceNetCtl"},
    {"sceNetInit", "Nlev7Lg8k3A", PS4KernelService::succeed, "libSceNet"},
    {"sceNetPoolCreate", "dgJBaeJnGpo", PS4KernelService::net_pool, "libSceNet"},
    // PlayGo: every chunk is installed and local, nothing is left to download.
    {"scePlayGoInitialize", "ts6GlZOKRrE", PS4KernelService::succeed, "libScePlayGo"},
    {"scePlayGoOpen", "M1Gma1ocrGE", PS4KernelService::playgo_open, "libScePlayGo"},
    {"scePlayGoClose", "Uco1I0dlDi8", PS4KernelService::succeed, "libScePlayGo"},
    {"scePlayGoTerminate", "MPe0EeBGM-E", PS4KernelService::succeed, "libScePlayGo"},
    {"scePlayGoGetLocus", "uWIYLFkkwqk", PS4KernelService::playgo_locus, "libScePlayGo"},
    {"scePlayGoGetProgress", "-RJWNMK3fC8", PS4KernelService::playgo_progress, "libScePlayGo"},
    {"scePlayGoGetToDoList", "Nn7zKwnA5q0", PS4KernelService::playgo_todo, "libScePlayGo"},
    {"scePlayGoGetEta", "v6EZ-YWRdMs", PS4KernelService::playgo_eta, "libScePlayGo"},
    {"scePlayGoGetInstallSpeed", "rvBSfTimejE", PS4KernelService::playgo_speed, "libScePlayGo"},
    {"scePlayGoSetInstallSpeed", "4AAcTU9R3XM", PS4KernelService::succeed, "libScePlayGo"},
    {"scePlayGoGetLanguageMask", "3OMbYZBaa50", PS4KernelService::playgo_language, "libScePlayGo"},
    {"scePlayGoSetLanguageMask", "LosLlHOpNqQ", PS4KernelService::succeed, "libScePlayGo"},
    {"scePlayGoGetChunkId", "73fF1MFU8hA", PS4KernelService::playgo_chunks, "libScePlayGo"},
    {"sceRandomGetRandomNumber", "PI7jIZj4pcE", PS4KernelService::random_number, "libSceRandom"},
    {"sceKernelGetFsSandboxRandomWord", "JGfTMBOdUJo", PS4KernelService::sandbox_word},
    // System modules are part of the HLE: loading one has nothing to do.
    {"sceSysmoduleLoadModule", "g8cM39EUZ6o", PS4KernelService::succeed, "libSceSysmodule"},
    // Audio (shadPS4 libraries/audio/audioout.cpp).
    {"sceAudioOutInit", "JfEPXVxhFqA", PS4KernelService::audio_init, "libSceAudioOut"},
    {"sceAudioOutOpen", "ekNvsT22rsY", PS4KernelService::audio_open, "libSceAudioOut"},
    {"sceAudioOutClose", "s1--uE9mBFw", PS4KernelService::audio_close, "libSceAudioOut"},
    {"sceAudioOutOutput", "QOQtbeDqsT4", PS4KernelService::audio_output, "libSceAudioOut"},
    {"sceAudioOutOutputs", "w3PdaSTSwGE", PS4KernelService::audio_outputs, "libSceAudioOut"},
    {"sceAudioOutGetPortState", "GrQ9s4IrNaQ", PS4KernelService::audio_port_state, "libSceAudioOut"},
    {"sceAudioOutGetLastOutputTime", "Ptlts326pds", PS4KernelService::audio_last_time, "libSceAudioOut"},
    {"sceAudioOutGetSystemState", "R5hemoKKID8", PS4KernelService::audio_system_state, "libSceAudioOut"},
    // libSceMouse / libSceKeyboard: no mouse or keyboard is connected.
    {"sceMouseInit", "Qs0wWulgl7U", PS4KernelService::succeed, "libSceMouse"},
    {"sceMouseOpen", "RaqxZIf6DvE", PS4KernelService::mouse_open, "libSceMouse"},
    {"sceMouseRead", "x8qnXqh-tiM", PS4KernelService::mouse_read, "libSceMouse"},
    {"sceMouseClose", "cAnT0Rw-IwU", PS4KernelService::mouse_close, "libSceMouse"},
    {"sceKeyboardInit", "wadT3QBCGY0", PS4KernelService::succeed, "libSceKeyboard"},
    {"sceKeyboardOpen", "HJ+KnEHcaxI", PS4KernelService::keyboard_open, "libSceKeyboard"},
    {"sceKeyboardReadState", "6HpE68bzX6M", PS4KernelService::keyboard_read, "libSceKeyboard"},
    {"sceKeyboardClose", "0LWei+c7RNc", PS4KernelService::succeed, "libSceKeyboard"},
    {"sceAudioOutSetVolume", "b+uAV89IlxE", PS4KernelService::succeed, "libSceAudioOut"},
    {"msync", "tZY4+SZNFhA", PS4KernelService::succeed, "libkernel", true},
    {"sceKernelMlock", "3k6kx-zOOSQ", PS4KernelService::succeed},
    // Files (shadPS4 kernel/file_system.cpp).
    {"sceKernelWrite", "4wSze92BhLI", PS4KernelService::write},
    {"write", "FxVZqBAA7ks", PS4KernelService::write, "libkernel", true},
    {"read", "DRuBt2pvICk", PS4KernelService::read, "libkernel", true},
    {"sceKernelPread", "+r3rMFwItV4", PS4KernelService::pread},
    {"sceKernelPwrite", "nKWi-N2HBV4", PS4KernelService::pwrite},
    {"sceKernelFsync", "fTx66l5iWIA", PS4KernelService::fsync},
    {"sceKernelFtruncate", "VW3TVZiM4-E", PS4KernelService::ftruncate},
    {"sceKernelTruncate", "WlyEA-sLDf0", PS4KernelService::truncate},
    {"sceKernelMkdir", "1-LFLmRFxxM", PS4KernelService::mkdir},
    {"sceKernelRmdir", "naInUjYt3so", PS4KernelService::rmdir},
    {"sceKernelRename", "52NcYU9+lEo", PS4KernelService::rename},
    {"sceKernelUnlink", "AUXVxWeJU-A", PS4KernelService::unlink},
    {"sceKernelGetdirentries", "taRWhTJFTgE", PS4KernelService::getdirentries},
    // Thread names are not kept: an empty one (Unreal Engine 4 logs them).
    {"scePthreadGetname", "How7B8Oet6k", PS4KernelService::thread_getname},
    // Imported by the libc games ship (Orbis error codes).
    {"scePthreadAttrGetschedparam", "FXPWHNk8Of0", PS4KernelService::attr_getschedparam},
    // Thread priorities are not applied (CoD reads and sets its threads'): the
    // default policy and priority are reported, a new one accepted.
    {"scePthreadGetschedparam", "P41kTWUS3EI", PS4KernelService::thread_getschedparam},
    {"scePthreadSetschedparam", "oIRFTjoILbg", PS4KernelService::succeed},
    // Hardware tuning and video output colour settings, without effect here.
    {"sceKernelSetFsstParam", "VjBtg5Btl94", PS4KernelService::succeed},
    {"sceKernelSetPrtAperture", "BohYr-F7-is", PS4KernelService::succeed},
    {"sceKernelSetGPO", "ca7v6Cxulzs", PS4KernelService::succeed},
    {"sceVideoOutColorSettingsSetGamma_", "DYhhWbJSeRg", PS4KernelService::succeed, "libSceVideoOut"},
    {"sceVideoOutAdjustColor_", "pv9CI5VC+R0", PS4KernelService::succeed, "libSceVideoOut"},
    {"scePthreadMutexReltimedlockNp", "IafI2PxcPnQ", PS4KernelService::mutex_reltimedlock},
    {"pthread_getname_np", "9HzfhdtESio", PS4KernelService::thread_getname, "libkernel", true},
    // libSceLibcInternal (see internal_memcpy_code).
    {"internal_atan", "OXmauLdQ8kY", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_atan_code, sizeof(internal_atan_code)},
    {"internal_atan2f", "EH-x713A99c", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_atan2f_code, sizeof(internal_atan2f_code)},
    {"internal_atanf", "weDug8QD-lE", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_atanf_code, sizeof(internal_atanf_code)},
    {"internal_cos", "2WE3BTYVwKM", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_cos_code, sizeof(internal_cos_code)},
    {"internal_cosf", "-P6FNMzk2Kc", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_cosf_code, sizeof(internal_cosf_code)},
    {"internal_expf", "8zsu04XNsZ4", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_expf_code, sizeof(internal_expf_code)},
    {"internal_logf", "RQXLbdT2lc4", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_logf_code, sizeof(internal_logf_code)},
    {"internal_memcmp", "DfivPArhucg", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_memcmp_code, sizeof(internal_memcmp_code)},
    {"internal_memcpy", "Q3VBxCXhUHs", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_memcpy_code, sizeof(internal_memcpy_code)},
    {"internal_memcpy_s", "NFLs+dRJGNg", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_memcpy_s_code, sizeof(internal_memcpy_s_code)},
    {"internal_memmove", "+P6FRGH4LfA", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_memmove_code, sizeof(internal_memmove_code)},
    {"internal_memset", "8zTFvBIAIN8", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_memset_code, sizeof(internal_memset_code)},
    {"internal_sincosf", "pztV4AF18iI", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_sincosf_code, sizeof(internal_sincosf_code)},
    {"internal_sinf", "Q4rRL34CEeE", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_sinf_code, sizeof(internal_sinf_code)},
    {"internal_strcmp", "Ovb2dSJOAuE", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_strcmp_code, sizeof(internal_strcmp_code)},
    {"internal_strlen", "j4ViWNHEgww", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_strlen_code, sizeof(internal_strlen_code)},
    {"internal_strncmp", "aesyjrHVWy4", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_strncmp_code, sizeof(internal_strncmp_code)},
    {"internal_strncpy", "6sJWiWSRuqk", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_strncpy_code, sizeof(internal_strncpy_code)},
    {"internal_strncpy_s", "YNzNkJzYqEg", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_strncpy_s_code, sizeof(internal_strncpy_s_code)},
    {"internal_tan", "T7uyNqP7vQA", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_tan_code, sizeof(internal_tan_code)},
    {"internal_tanf", "ZE6RNL+eLbk", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_tanf_code, sizeof(internal_tanf_code)},
    {"internal_sin", "H8ya2H00jbI", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_sin_code, sizeof(internal_sin_code)},
    {"internal_exp", "NVadfnzQhHQ", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_exp_code, sizeof(internal_exp_code)},
    {"internal_exp2", "dnaeGXbjP6E", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_exp2_code, sizeof(internal_exp2_code)},
    {"internal_log", "rtV7-jWC6Yg", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_log_code, sizeof(internal_log_code)},
    {"internal_log10", "WuMbPBKN1TU", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_log10_code, sizeof(internal_log10_code)},
    {"internal_atan2", "HUbZmOnT-Dg", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_atan2_code, sizeof(internal_atan2_code)},
    {"internal_asin", "7Ly52zaL44Q", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_asin_code, sizeof(internal_asin_code)},
    {"internal_acos", "JBcgYuW8lPU", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_acos_code, sizeof(internal_acos_code)},
    {"internal_sincos", "jMB7EFyu30Y", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_sincos_code, sizeof(internal_sincos_code)},
    {"internal_pow", "9LCjpWyQ5Zc", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_pow_code, sizeof(internal_pow_code)},
    {"internal_acosf", "QI-x0SL8jhw", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_acosf_code, sizeof(internal_acosf_code)},
    {"internal_asinf", "GZWjF-YIFFk", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_asinf_code, sizeof(internal_asinf_code)},
    {"internal_exp2f", "wuAQt-j+p4o", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_exp2f_code, sizeof(internal_exp2f_code)},
    {"internal_log10f", "lhpd6Wk6ccs", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_log10f_code, sizeof(internal_log10f_code)},
    {"internal_powf", "1D0H2KNjshE", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_powf_code, sizeof(internal_powf_code)},
    {"internal_strcat", "Ls4tzzhimqQ", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_strcat_code, sizeof(internal_strcat_code)},
    {"internal_strchr", "ob5xAW4ln-0", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_strchr_code, sizeof(internal_strchr_code)},
    {"internal_strcpy_s", "5Xa2ACNECdo", PS4KernelService::succeed, "libSceLibcInternal", false, false, 0, internal_strcpy_s_code, sizeof(internal_strcpy_s_code)},
    // libc start-up (Crash Bandicoot 4): thread exit handlers and sanitizer
    // replacement tables, none here.
    {"_sceKernelSetThreadAtexitCount", "pB-yGZ2nQ9o", PS4KernelService::succeed},
    {"_sceKernelSetThreadAtexitReport", "WhCc1w3EhSI", PS4KernelService::succeed},
    {"_sceKernelRtldThreadAtexitIncrement", "Tz4RNUCBbGI", PS4KernelService::succeed},
    {"_sceKernelRtldThreadAtexitDecrement", "8OnWXlgQlvo", PS4KernelService::succeed},
    {"sceKernelGetSanitizerMallocReplaceExternal", "py6L8jiVAN8", PS4KernelService::succeed},
    {"sceKernelGetSanitizerNewReplaceExternal", "bnZxYgAFeA0", PS4KernelService::succeed},
    // Crash Bandicoot 4 (Unreal Engine 4), after shadPS4. A schedule
    // or timestamp change does nothing here; select only times out.
    {"getpid", "HoLVWNanBBc", PS4KernelService::process_id, "libkernel", true},
    {"close", "bY-PO6JhzhQ", PS4KernelService::close, "libkernel", true},
    {"stat", "E6ao34wPw+U", PS4KernelService::stat, "libkernel", true},
    {"usleep", "QcteRwbsnV0", PS4KernelService::usleep, "libkernel", true},
    {"rmdir", "c7ZnT7V1B98", PS4KernelService::rmdir, "libkernel", true},
    {"select", "T8fER+tIGgk", PS4KernelService::succeed, "libkernel", true},
    {"pthread_getspecific", "0-KXaS70xy4", PS4KernelService::get_specific, "libkernel", true},
    {"pthread_getthreadid_np", "EI-5-jlq2dE", PS4KernelService::thread_id, "libkernel", true},
    {"pthread_getschedparam", "FIs3-UQT9sg", PS4KernelService::sched_param_get, "libkernel", true},
    {"pthread_setschedparam", "Xs9hdiD7sAA", PS4KernelService::succeed, "libkernel", true},
    {"sched_get_priority_max", "CBNtXOoef-E", PS4KernelService::sched_priority_max, "libkernel", true},
    {"sched_get_priority_min", "m0iS6jNsXds", PS4KernelService::sched_priority_min, "libkernel", true},
    {"_sceKernelSetThreadDtors", "rNhWz+lvOMU", PS4KernelService::succeed},
    {"sceKernelGetdents", "j2AIqSqJP0w", PS4KernelService::getdents},
    {"sceKernelChmod", "fgIsQ10xYVA", PS4KernelService::succeed},
    {"sceKernelUtimes", "0Cq8ipKr9n0", PS4KernelService::succeed},
    {"sceKernelAvailableFlexibleMemorySize", "aNz11fnnzi4", PS4KernelService::flexible_available},
    {"sceKernelGetPrtAperture", "L0v2Go5jOuM", PS4KernelService::prt_aperture},
    {"sceKernelAioInitializeImpl", "vYU8P9Td2Zo", PS4KernelService::succeed},
    {"sceKernelAioInitializeParam", "nu4a0-arQis", PS4KernelService::succeed},
    {"sceKernelAioDeleteRequest", "5TgME6AYty4", PS4KernelService::succeed},
    {"sceKernelAioSubmitReadCommands", "HgX7+AORI58", PS4KernelService::aio_read},
    {"sceKernelAioSubmitWriteCommands", "XQ8C8y+de+E", PS4KernelService::aio_write},
    {"sceKernelAioWaitRequest", "KOF-oJbQVvc", PS4KernelService::aio_wait},
    // Requests complete on submission (aio_read): polls, waits and cancels find them done.
    {"sceKernelAioPollRequest", "2pOuoWoCxdk", PS4KernelService::aio_wait},
    {"sceKernelAioCancelRequest", "fR521KIGgb8", PS4KernelService::aio_wait},
    {"sceKernelAioPollRequests", "o7O4z3jwKzo", PS4KernelService::aio_states},
    {"sceKernelAioWaitRequests", "lgK+oIWkJyA", PS4KernelService::aio_states},
    {"sceKernelAioCancelRequests", "3Lca1XBrQdY", PS4KernelService::aio_states},
    {"sceKernelAioDeleteRequests", "Ft3EtsZzAoY", PS4KernelService::succeed},
    {"sceKernelAioSetParam", "9WK-vhNXimw", PS4KernelService::succeed},
    {"sceKernelAioSubmitReadCommandsMultiple", "lXT0m3P-vs4", PS4KernelService::aio_read_multiple},
    {"sceKernelAioSubmitWriteCommandsMultiple", "xT3Cpz0yh6Y", PS4KernelService::aio_write_multiple},
    {"sceKernelMemoryPoolReserve", "pU-QydtGcGY", PS4KernelService::pool_reserve},
    {"sceKernelMemoryPoolCommit", "Vzl66WmfLvk", PS4KernelService::pool_commit},
    {"sceKernelMemoryPoolDecommit", "LXo1tpFqJGs", PS4KernelService::pool_decommit},
    {"sceKernelMemoryPoolExpand", "qCSfqDILlns", PS4KernelService::pool_expand},
    {"sceKernelMemoryPoolBatch", "YN878uKRBbE", PS4KernelService::pool_batch},
    {"kqueue", "nh2IFMgKTv8", PS4KernelService::posix_kqueue, "libkernel", true},
    {"kevent", "RW-GEfpnsqg", PS4KernelService::posix_kevent, "libkernel", true},
    // No network: every socket call fails as if the protocol were unsupported.
    {"accept", "3e+4Iv7IJ8U", PS4KernelService::net_unavailable, "libkernel", true},
    {"bind", "KuOmgKoqCdY", PS4KernelService::net_unavailable, "libkernel", true},
    {"connect", "XVL8So3QJUk", PS4KernelService::net_unavailable, "libkernel", true},
    {"getpeername", "TXFFFiNldU8", PS4KernelService::net_unavailable, "libkernel", true},
    {"getsockname", "RenI1lL1WFk", PS4KernelService::net_unavailable, "libkernel", true},
    {"getsockopt", "6O8EwYOgH9Y", PS4KernelService::net_unavailable, "libkernel", true},
    {"listen", "pxnCmagrtao", PS4KernelService::net_unavailable, "libkernel", true},
    {"recv", "Ez8xjo9UF4E", PS4KernelService::net_unavailable, "libkernel", true},
    {"recvfrom", "lUk6wrGXyMw", PS4KernelService::net_unavailable, "libkernel", true},
    {"send", "fZOeZIOEmLw", PS4KernelService::net_unavailable, "libkernel", true},
    {"sendto", "oBr313PppNE", PS4KernelService::net_unavailable, "libkernel", true},
    {"setsockopt", "fFxGkxF2bVo", PS4KernelService::net_unavailable, "libkernel", true},
    {"shutdown", "TUuiYS2kE8s", PS4KernelService::net_unavailable, "libkernel", true},
    {"socket", "TU-d9PfIHPM", PS4KernelService::net_unavailable, "libkernel", true},
    {"sceVideoOutWaitVblank", "j6RaAUlaLv0", PS4KernelService::succeed, "libSceVideoOut"},
    {"sceVideoOutGetDeviceCapabilityInfo", "kGVLc3htQE8", PS4KernelService::video_capability, "libSceVideoOut"},
    {"sceVideoOutConfigureOutputMode_", "N1bEoJ4SRw4", PS4KernelService::succeed, "libSceVideoOut"},
    {"sceVideoOutModeSetAny_", "pjkDsgxli6c", PS4KernelService::succeed, "libSceVideoOut"},
    {"sceVideoOutSetWindowModeMargins", "MTxxrOCeSig", PS4KernelService::succeed, "libSceVideoOut"},
    {"scePadDeviceClassGetExtendedInformation", "AcslpN1jHR8", PS4KernelService::pad_class_information, "libScePad"},
    {"scePadGetExtControllerInformation", "hGbf2QTBmqc", PS4KernelService::pad_ext_information, "libScePad"},
    {"sceRemoteplayGetConnectionStatus", "g3PNjYKWqnQ", PS4KernelService::remoteplay_status, "libSceRemoteplay"},
    // No Remote Play session ever starts: allowing or forbidding it changes nothing.
    {"sceRemoteplayInitialize", "k1SwgkMSOM8", PS4KernelService::succeed, "libSceRemoteplay"},
    {"sceRemoteplayTerminate", "BOwybKVa3Do", PS4KernelService::succeed, "libSceRemoteplay"},
    {"sceRemoteplayApprove", "xQeIryTX7dY", PS4KernelService::succeed, "libSceRemoteplay"},
    {"sceRemoteplayProhibit", "mrNh78tBpmg", PS4KernelService::succeed, "libSceRemoteplay"},
    {"sceRemoteplayProhibitStreaming", "7QLrixwVHcU", PS4KernelService::succeed, "libSceRemoteplay"},
    {"sceRemoteplaySetProhibition", "Rf0XMVR7xPw", PS4KernelService::succeed, "libSceRemoteplay"},
    {"sceRemoteplaySetProhibitionForce", "jGDANkzYf30", PS4KernelService::succeed, "libSceRemoteplay"},
    {"scePadSetLightBar", "RR4novUEENY", PS4KernelService::succeed, "libScePad"},
    {"scePadResetLightBar", "DscD1i9HX1w", PS4KernelService::succeed, "libScePad"},
    {"scePadSetVibration", "yFVnOdGxvZY", PS4KernelService::succeed, "libScePad"},
    {"scePadResetOrientation", "rIZnR6eSpvk", PS4KernelService::succeed, "libScePad"},
    {"sceSysmoduleIsLoaded", "fMP5NHUOaMk", PS4KernelService::succeed, "libSceSysmodule"},
    {"sceSysmoduleLoadModuleInternalWithArg", "hHrGoGoNf+s", PS4KernelService::succeed, "libSceSysmodule"},
    {"sceSysmoduleUnloadModule", "eR2bZFAAU0Q", PS4KernelService::succeed, "libSceSysmodule"},
    {"sceSysmoduleGetModuleInfoForUnwind", "4fU5yvOkVG4", PS4KernelService::module_info_unwind, "libSceSysmodule"},
    {"sceDiscMapIsRequestOnHDD", "lbQKqsERhtE", PS4KernelService::discmap_no_bitmap, "libSceDiscMap"},
    {"Func_7C980FFB0AA27E7A", "fJgP+wqifno", PS4KernelService::discmap_flags, "libSceDiscMap"},
    {"sceCommonDialogInitialize", "uoUpLGNkygk", PS4KernelService::succeed, "libSceCommonDialog"},
    {"sceScreenShotEnable", "2xxUtuC-RzE", PS4KernelService::succeed, "libSceScreenShot"},
    {"sceScreenShotDisable", "tIYf0W5VTi8", PS4KernelService::succeed, "libSceScreenShot"},
    {"sceNetCtlTerm", "Z4wwCFiBELQ", PS4KernelService::succeed, "libSceNetCtl"},
    // Mortal Kombat: Legacy Kollection (Digital Eclipse), after shadPS4.
    // POSIX names the PlayFab and Party libraries import from libScePosix.
    {"open", "wuCroIGjt2g", PS4KernelService::open, "libkernel", true},
    {"read", "AqBioC2vF3I", PS4KernelService::read, "libkernel", true},
    {"write", "FN4gaPmuFV8", PS4KernelService::write, "libkernel", true},
    {"lseek", "Oy6IpwgtYOk", PS4KernelService::lseek, "libkernel", true},
    {"fstat", "mqQMh1zPPT8", PS4KernelService::fstat, "libkernel", true},
    {"ftruncate", "ih4CD9-gghM", PS4KernelService::ftruncate, "libkernel", true},
    {"munmap", "UqDGjXA5yUM", PS4KernelService::munmap, "libkernel", true},
    {"mprotect", "YQOfxL4QfeU", PS4KernelService::mprotect, "libkernel", true},
    {"mlock", "mTBZfEal2Bw", PS4KernelService::succeed, "libkernel", true},
    {"madvise", "Jahsnh4KKkg", PS4KernelService::succeed, "libkernel", true},
    {"flock", "9eMlfusH4sU", PS4KernelService::succeed, "libkernel", true},
    {"fcntl", "8nY19bKoiZk", PS4KernelService::succeed, "libkernel", true},
    // Timed locks and attribute calls (pthread_* names return errno values).
    {"pthread_mutex_timedlock", "Io9+nTKXZtA", PS4KernelService::mutex_timedlock_abs},
    {"pthread_rwlock_timedrdlock", "lb8lnYo-o7k", PS4KernelService::rwlock_rd_abs},
    {"pthread_rwlock_timedwrlock", "9zklzAl9CGM", PS4KernelService::rwlock_wr_abs},
    // The reltimed ones take microseconds (u32); the sce names return Orbis codes.
    {"pthread_rwlock_reltimedrdlock_np", "dYv-+If2GPk", PS4KernelService::rwlock_rd_us},
    {"pthread_rwlock_reltimedwrlock_np", "RRnSj8h8VR4", PS4KernelService::rwlock_wr_us},
    {"scePthreadRwlockTimedrdlock", "iPtZRWICjrM", PS4KernelService::rwlock_rd_us},
    {"scePthreadRwlockTimedwrlock", "adh--6nIqTk", PS4KernelService::rwlock_wr_us},
    {"pthread_rwlockattr_init", "xFebsA4YsFI", PS4KernelService::succeed},
    {"pthread_rwlockattr_destroy", "qsdmgXjqSgk", PS4KernelService::succeed},
    {"pthread_rwlockattr_settype_np", "8NuOHiTr1Vw", PS4KernelService::succeed},
    {"pthread_rwlockattr_gettype_np", "l+bG5fsYkhg", PS4KernelService::out_zero},
    {"pthread_rwlockattr_setpshared", "OuKg+kRDD7U", PS4KernelService::succeed},
    {"pthread_rwlockattr_getpshared", "VqEMuCv-qHY", PS4KernelService::out_zero},
    {"scePthreadRwlockattrInit", "yOfGg-I1ZII", PS4KernelService::succeed},
    {"scePthreadRwlockattrDestroy", "i2ifZ3fS2fo", PS4KernelService::succeed},
    {"scePthreadRwlockattrSettype", "h-OifiouBd8", PS4KernelService::succeed},
    {"scePthreadRwlockattrGettype", "Kyls1ChFyrc", PS4KernelService::out_zero},
    {"pthread_attr_setstack", "-SrbXpGR1f0", PS4KernelService::attr_setstack},
    {"pthread_attr_getstack", "vQm4fDEsWi8", PS4KernelService::attr_getstack},
    {"pthread_attr_getguardsize", "JNkVVsVDmOk", PS4KernelService::attr_getguardsize},
    {"scePthreadAttrGetguardsize", "txHtngJ+eyc", PS4KernelService::attr_getguardsize},
    {"pthread_attr_getschedpolicy", "RtLRV-pBTTY", PS4KernelService::attr_getpolicy},
    {"scePthreadAttrGetschedpolicy", "NMyIQ9WgWbU", PS4KernelService::attr_getpolicy},
    {"pthread_attr_getinheritsched", "oLjPqUKhzes", PS4KernelService::attr_getinherit},
    {"scePthreadAttrGetinheritsched", "lpMP8HhkBbg", PS4KernelService::attr_getinherit},
    {"pthread_attr_getschedparam", "qlk9pSLsUmM", PS4KernelService::attr_getschedparam},
    {"pthread_attr_getscope", "e2G+cdEkOmU", PS4KernelService::out_zero},
    {"pthread_attr_getstackaddr", "DxmIMUQ-wXY", PS4KernelService::out_zero},
    {"scePthreadAttrGetstackaddr", "Ru36fiTtJzA", PS4KernelService::out_zero},
    {"pthread_attr_setschedpolicy", "JarMIy8kKEY", PS4KernelService::succeed},
    {"pthread_attr_setscope", "xesmlSI-KCI", PS4KernelService::succeed},
    {"pthread_attr_setstackaddr", "suCrEbr0xIQ", PS4KernelService::succeed},
    {"scePthreadAttrSetstackaddr", "F+yfmduIBB8", PS4KernelService::succeed},
    {"scePthreadAttrSetcreatesuspend", "GZSR0Ooae9Q", PS4KernelService::succeed},
    {"pthread_attr_get_np", "Ucsu-OK+els", PS4KernelService::attr_get_np},
    {"pthread_mutexattr_getprotocol", "yDaWxUE50s0", PS4KernelService::out_zero},
    {"scePthreadMutexattrGetprotocol", "GoTmFeui+hQ", PS4KernelService::out_zero},
    {"pthread_mutexattr_getpshared", "PmL-TwKUzXI", PS4KernelService::out_zero},
    {"pthread_mutexattr_setpshared", "EXv3ztGqtDM", PS4KernelService::succeed},
    {"scePthreadMutexattrSetpshared", "mxKx9bxXF2I", PS4KernelService::succeed},
    {"pthread_mutexattr_setprioceiling", "ZLvf6lVAc4M", PS4KernelService::succeed},
    {"scePthreadMutexattrSetprioceiling", "532IaQguwMg", PS4KernelService::succeed},
    {"pthread_mutexattr_getprioceiling", "+m8+quqOwhM", PS4KernelService::out_zero},
    {"scePthreadMutexattrGetprioceiling", "SgjMpyH9Z9I", PS4KernelService::out_zero},
    {"pthread_condattr_getclock", "cTDYxTUNPhM", PS4KernelService::out_zero},
    {"pthread_condattr_getpshared", "h0qUqSuOmC8", PS4KernelService::out_zero},
    {"pthread_condattr_setpshared", "3BpP850hBT4", PS4KernelService::succeed},
    {"scePthreadCondattrInit", "m5-2bsNfv7s", PS4KernelService::succeed},
    {"scePthreadCondattrDestroy", "waPcxYiR3WA", PS4KernelService::succeed},
    // The other POSIX names of the file calls (also imported from libScePosix):
    // without them a game's mkdir or unlink "succeeded" without doing anything.
    {"_open", "6c3rCVE-fTU", PS4KernelService::open, "libkernel", true},
    {"_close", "NNtFaKJbPt0", PS4KernelService::close, "libkernel", true},
    {"_fcntl", "t0fXUzq61Z4", PS4KernelService::succeed, "libkernel", true},
    {"pread", "ezv-RSBNKqI", PS4KernelService::pread, "libkernel", true},
    {"pwrite", "C2kJ-byS5rM", PS4KernelService::pwrite, "libkernel", true},
    {"readv", "I7ImcLds-uU", PS4KernelService::readv, "libkernel", true},
    {"_readv", "+WRlkKjZvag", PS4KernelService::readv, "libkernel", true},
    {"writev", "Z2aKdxzS4KE", PS4KernelService::writev, "libkernel", true},
    {"_writev", "YSHRBRLn2pI", PS4KernelService::writev, "libkernel", true},
    {"mkdir", "JGMio+21L4c", PS4KernelService::mkdir, "libkernel", true},
    {"rename", "NN01qLRhiqU", PS4KernelService::rename, "libkernel", true},
    {"unlink", "VAzswvTOCzI", PS4KernelService::unlink, "libkernel", true},
    {"fsync", "juWbTNM+8hw", PS4KernelService::fsync, "libkernel", true},
    {"truncate", "ayrtszI7GBg", PS4KernelService::truncate, "libkernel", true},
    {"getdents", "2G6i6hMIUUY", PS4KernelService::getdents, "libkernel", true},
    {"chmod", "z0dtnPxYgtg", PS4KernelService::succeed, "libkernel", true},
    {"sleep", "0wu33hunNdE", PS4KernelService::kernel_sleep, "libkernel", true},
    {"sysconf", "mkawd0NA9ts", PS4KernelService::sysconf, "libkernel", true},
    // More of libkernel's POSIX and sce calls (names checked against their NIDs).
    {"sceKernelWritev", "kAt6VDbHmro", PS4KernelService::writev},
    {"sceKernelPreadv", "yTj62I7kw4s", PS4KernelService::preadv},
    {"sceKernelPwritev", "mBd4AfLP+u8", PS4KernelService::pwritev},
    {"pwritev", "FCcmRZhWtOk", PS4KernelService::pwritev, "libkernel", true},
    {"sceKernelFdatasync", "30Rh4ixbKy4", PS4KernelService::fsync},
    {"sceKernelFchmod", "UtszJWHrDcA", PS4KernelService::succeed},
    {"fchmod", "n01yNbQO5W4", PS4KernelService::succeed, "libkernel", true},
    {"utimes", "GDuV00CHrUg", PS4KernelService::succeed, "libkernel", true},
    {"futimes", "+0EDo7YzcoU", PS4KernelService::succeed, "libkernel", true},
    {"sceKernelFutimes", "NLq2b1jOaN0", PS4KernelService::succeed},
    {"sigemptyset", "+F7C-hdk7+E", PS4KernelService::sigset_empty, "libkernel", true},
    {"sigpending", "hpoDTzy9Yy0", PS4KernelService::sigset_empty, "libkernel", true}, // nothing pending
    {"sigaddset", "JUimFtKe0Kc", PS4KernelService::sigset_add, "libkernel", true},
    {"sigdelset", "Nd-u09VFSCA", PS4KernelService::sigset_del, "libkernel", true},
    {"sigismember", "JnNl8Xr-z4Y", PS4KernelService::sigset_member, "libkernel", true},
    {"pthread_sigmask", "JZKw5+Wrnaw", PS4KernelService::sig_mask},
    {"sigaction", "KiJEPEWRyUY", PS4KernelService::sig_action, "libkernel", true},
    {"sigaltstack", "sHziAegVp74", PS4KernelService::sig_altstack, "libkernel", true},
    {"pthread_kill", "yH-uQW3LbX0", PS4KernelService::succeed}, // signals are never delivered
    // pthread_create_name_np(thread*, attr, entry, arg, name): scePthreadCreate's arguments.
    {"pthread_create_name_np", "Jmi+9w9u0E4", PS4KernelService::thread_create},
    {"pthread_rename_np", "9vyP6Z7bqzc", PS4KernelService::succeed},
    {"pthread_setprio", "a2P9wYGeZvc", PS4KernelService::succeed},
    {"pthread_setcancelstate", "lZzFeSxPl08", PS4KernelService::optional_zero},
    {"pthread_setcanceltype", "2dEhvvjlq30", PS4KernelService::optional_zero},
    {"scePthreadSetcancelstate", "OAmWq+OHSjw", PS4KernelService::optional_zero},
    {"scePthreadSetcanceltype", "sCJd99Phct0", PS4KernelService::optional_zero},
    {"pthread_getaffinity_np", "Jb2uGFMr688", PS4KernelService::affinity_np},
    {"pthread_setaffinity_np", "5KWrg7-ZqvE", PS4KernelService::succeed},
    {"pthread_attr_getaffinity_np", "-wzZ7dvA7UU", PS4KernelService::affinity_np},
    {"pthread_attr_setaffinity_np", "o8pd4juNbgc", PS4KernelService::succeed},
    {"pthread_mutex_setname_np", "nTxZBp8YNGc", PS4KernelService::succeed},
    {"pthread_cond_setname_np", "EZ8h70dtFLg", PS4KernelService::succeed},
    {"pthread_rwlock_setname_np", "Uwxgnsi3xeM", PS4KernelService::succeed},
    {"sem_setname", "-wUggz2S5yk", PS4KernelService::succeed, "libkernel", true},
    // sem_reltimedwait_np(sem*, u32 usec): scePthreadSemTimedwait's relative wait, errno results.
    {"sem_reltimedwait_np", "4SbrhCozqQU", PS4KernelService::psem_timedwait, "libkernel", true},
    // Signalto wakes one given thread: waking every waiter is allowed (spurious wakeups).
    {"pthread_cond_signalto_np", "CI6Qy73ae10", PS4KernelService::cond_broadcast},
    {"scePthreadCondSignalto", "o69RpYO-Mu0", PS4KernelService::cond_broadcast},
    {"pthread_barrierattr_getpshared", "a5JZMyjFV68", PS4KernelService::out_zero},
    {"pthread_barrierattr_setpshared", "jqrGJJxFhmU", PS4KernelService::succeed},
    {"scePthreadBarrierattrGetpshared", "SkutDtgqJ9g", PS4KernelService::out_zero},
    {"scePthreadBarrierattrSetpshared", "NpfpcLf5PYM", PS4KernelService::succeed},
    {"scePthreadCondattrGetclock", "6qM3kO5S3Oo", PS4KernelService::out_zero},
    {"scePthreadCondattrGetpshared", "Dn-DRWi9t54", PS4KernelService::out_zero},
    {"scePthreadCondattrSetclock", "c-bxj027czs", PS4KernelService::succeed},
    {"scePthreadCondattrSetpshared", "6xMew9+rZwI", PS4KernelService::succeed},
    {"scePthreadRwlockattrSetpshared", "-ZvQH18j10c", PS4KernelService::succeed},
    {"scePthreadMutexattrGetpshared", "losEubHc64c", PS4KernelService::out_zero},
    {"scePthreadAttrGetscope", "+7B2AEKKns8", PS4KernelService::out_zero},
    {"scePthreadAttrSetscope", "YdZfEZfRnPk", PS4KernelService::succeed},
    {"sceKernelError", "D4yla3vx4tY", PS4KernelService::kernel_error_code},
    {"sceKernelGettimezone", "kOcnerypnQA", PS4KernelService::kernel_timezone},
    {"sceKernelGetOpenPsId", "DLORcroUqbc", PS4KernelService::open_psid},
    {"sceKernelGetAllowedSdkVersionOnSystem", "YeU23Szo3BM", PS4KernelService::allowed_sdk},
    {"sceKernelMunlock", "xQIIfJ860sk", PS4KernelService::succeed},
    {"sceKernelEnableDmemAliasing", "usHTMoFoBTM", PS4KernelService::succeed},
    {"sceKernelClearVirtualRangeName", "mkgXxsoxWHg", PS4KernelService::succeed},
    {"sceKernelSettimeofday", "ChCOChPU-YM", PS4KernelService::succeed}, // the host clock is not changed
    // MapNamedSystemFlexibleMemory takes MapNamedFlexibleMemory's arguments; the
    // configured flexible size is the one AvailableFlexibleMemorySize reports.
    {"sceKernelMapNamedSystemFlexibleMemory", "kc+LEEIYakc", PS4KernelService::flexible_map},
    {"sceKernelConfiguredFlexibleMemorySize", "n1-v6FgU7MQ", PS4KernelService::flexible_available},
    {"sceKernelGetModuleList2", "ZzzC3ZGVAkc", PS4KernelService::module_list},
    {"sceKernelGetModuleInfo2", "QgsKEUfkqMA", PS4KernelService::module_info},
    // libSceZlib (sceSysmoduleLoadModule(ZLIB)): zlib streams inflated into game buffers.
    {"sceZlibInitialize", "m1YErdIXCp4", PS4KernelService::zlib_init, "libSceZlib"},
    {"sceZlibFinalize", "6na+Sa-B83w", PS4KernelService::zlib_finalize, "libSceZlib"},
    {"sceZlibInflate", "TLar1HULv1Q", PS4KernelService::zlib_inflate, "libSceZlib"},
    {"sceZlibWaitForDone", "uB8VlDD4e0s", PS4KernelService::zlib_wait, "libSceZlib"},
    {"sceZlibGetResult", "2eDcGHC0YaM", PS4KernelService::zlib_result, "libSceZlib"},
    // libScePngDec: PNG images decoded into game buffers (maxps4_png_decode.h).
    {"scePngDecQueryMemorySize", "-6srIGbLTIU", PS4KernelService::png_query, "libScePngDec"},
    {"scePngDecCreate", "m0uW+8pFyaw", PS4KernelService::png_create, "libScePngDec"},
    {"scePngDecDelete", "QbD+eENEwo8", PS4KernelService::png_delete, "libScePngDec"},
    {"scePngDecParseHeader", "U6h4e5JRPaQ", PS4KernelService::png_parse_header, "libScePngDec"},
    {"scePngDecDecode", "WC216DD3El4", PS4KernelService::png_decode, "libScePngDec"},
    // libSceAudioIn: no microphone; a game's capture thread gets silence at the device's pace.
    {"sceAudioInInit", "SxQprgjttKE", PS4KernelService::succeed, "libSceAudioIn"},
    {"sceAudioInOpen", "5NE8Sjc7VC8", PS4KernelService::audioin_open, "libSceAudioIn"},
    {"sceAudioInHqOpen", "nya-R5gDYhM", PS4KernelService::audioin_open, "libSceAudioIn"},
    {"sceAudioInInput", "LozEOU8+anM", PS4KernelService::audioin_input, "libSceAudioIn"},
    {"sceAudioInClose", "Jh6WbHhnI68", PS4KernelService::audioin_close, "libSceAudioIn"},
    {"sceAudioInGetSilentState", "BohEAQ7DlUE", PS4KernelService::audioin_silent, "libSceAudioIn"},
    {"clock_getres", "smIj7eqzZE8", PS4KernelService::clock_getres, "libkernel", true},
    {"pthread_equal", "7Xl257M4VNI", PS4KernelService::thread_equal, "libkernel", true},
    {"pthread_condattr_setclock", "EjllaAqAPZo", PS4KernelService::succeed, "libkernel", true},
    {"sem_init", "pDuPEf3m4fI", PS4KernelService::sem_init, "libkernel", true},
    {"sem_destroy", "cDW233RAwWo", PS4KernelService::sem_destroy, "libkernel", true},
    {"sem_wait", "YCV5dGGBcCo", PS4KernelService::sem_wait, "libkernel", true},
    {"sem_post", "IKP8typ0QUk", PS4KernelService::sem_post, "libkernel", true},
    {"sem_timedwait", "w5IHyvahg-o", PS4KernelService::sem_timedwait, "libkernel", true},
    {"sem_trywait", "WBWzsRifCEA", PS4KernelService::sem_trywait, "libkernel", true},
    {"sem_getvalue", "Bq+LRV-N6Hk", PS4KernelService::sem_getvalue, "libkernel", true},
    // scePthreadSem*: the same semaphores, Orbis error codes returned (no
    // errno); Init's flag must be 0 like sem_init's pshared, Timedwait's
    // timeout is relative, in microseconds.
    {"scePthreadSemInit", "GEnUkDZoUwY", PS4KernelService::sem_init},
    {"scePthreadSemDestroy", "Vwc+L05e6oE", PS4KernelService::sem_destroy},
    {"scePthreadSemWait", "C36iRE0F5sE", PS4KernelService::sem_wait},
    {"scePthreadSemPost", "aishVAiFaYM", PS4KernelService::sem_post},
    {"scePthreadSemTrywait", "H2a+IN9TP0E", PS4KernelService::sem_trywait},
    {"scePthreadSemTimedwait", "fjN6NQHhK8k", PS4KernelService::psem_timedwait},
    {"scePthreadSemGetvalue", "DjpBvGlaWbQ", PS4KernelService::sem_getvalue},
    // Barriers: pthread_* names get POSIX results (pthread_token), sce* Orbis codes.
    {"pthread_barrier_init", "ZsXLFtd2jqQ", PS4KernelService::barrier_init},
    {"pthread_barrier_wait", "CawZgCYqXWk", PS4KernelService::barrier_wait},
    {"pthread_barrier_destroy", "+Pqub9HZCPo", PS4KernelService::barrier_destroy},
    {"pthread_barrierattr_init", "4nqCnLJSvck", PS4KernelService::barrierattr_init},
    {"pthread_barrierattr_destroy", "AsCQCYTbe80", PS4KernelService::succeed},
    {"pthread_barrier_init", "ZsXLFtd2jqQ", PS4KernelService::barrier_init, "libScePosix"},
    {"pthread_barrier_wait", "CawZgCYqXWk", PS4KernelService::barrier_wait, "libScePosix"},
    {"pthread_barrier_destroy", "+Pqub9HZCPo", PS4KernelService::barrier_destroy, "libScePosix"},
    {"scePthreadBarrierInit", "5dgOEPsEGqw", PS4KernelService::barrier_init},
    {"scePthreadBarrierWait", "t9vVyTglqHQ", PS4KernelService::barrier_wait},
    {"scePthreadBarrierDestroy", "HudB2Jv2MPY", PS4KernelService::barrier_destroy},
    {"scePthreadBarrierattrInit", "SDkV9xhINKI", PS4KernelService::barrierattr_init},
    {"scePthreadBarrierattrDestroy", "oT-j4DqJHY8", PS4KernelService::succeed},
    {"recvmsg", "hI7oVeOluPM", PS4KernelService::net_unavailable, "libkernel", true},
    {"sendmsg", "aNeavPDNKzA", PS4KernelService::net_unavailable, "libkernel", true},
    {"inet_ntop", "5jRCs2axtr4", PS4KernelService::net_ntop, "libkernel", true},
    {"inet_pton", "4n51s0zEf0c", PS4KernelService::net_pton, "libkernel", true},
    {"sceKernelUuidCreate", "Xjoosiw+XPI", PS4KernelService::uuid_create},
    {"sceKernelCheckReachability", "uWyW3v98sU4", PS4KernelService::succeed},
    // libSceNet without a network: sockets and the resolver fail, the rest is accepted.
    {"sceNetAccept", "PIWqhn9oSxc", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetBind", "bErx49PgxyY", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetConnect", "OXXX4mUk3uk", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetGetsockname", "hoOAofhhRvE", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetGetsockopt", "xphrZusl78E", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetListen", "kOj1HiAGE54", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetRecvmsg", "wvuUDv0jrMI", PS4KernelService::net_unavailable, "libSceNet"},
    // Offline: datagrams, peer and socket queries, ioctl, DNS and the resolver
    // refused as the other socket calls are (the missing-import stub answered
    // 0, a success). The random words, process time and sleep work.
    {"sceNetRecvfrom", "304ooNZxWDY", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetSendto", "gvD1greCu0A", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetGetpeername", "TCkRD0DWNLg", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetGetSockInfo", "hLuXdjHnhiI", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetIoctl", "ghqRRVQxqKo", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetResolverStartNtoa", "Nd91WaWmG2w", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetResolverStartAton", "Apb4YDxKsRI", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetResolverStartNtoaMultipleRecordsEx", "sT4nBQKUPqM", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetResolverAbort", "AzqoBha7js4", PS4KernelService::succeed, "libSceNet"},
    {"sceNetGetDnsInfo", "nCL0NyZsd5A", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetSetDnsInfo", "B-M6KjO8-+w", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetGetRandom", "G3O2j9f5z00", PS4KernelService::net_random, "libSceNet"},
    {"sceNetGetSystemTime", "p2vxsE2U3RQ", PS4KernelService::net_system_time, "libSceNet"},
    {"sceNetUsleep", "bjrzRLFali0", PS4KernelService::net_usleep, "libSceNet"},
    {"sceNetSendmsg", "2eKbgcboJso", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetSetsockopt", "2mKX2Spso7I", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetShutdown", "TSM6whtekok", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetSocket", "Q4qBuN-c0ZM", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetResolverCreate", "C4UgDHHPvdw", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetResolverStartNtoaMultipleRecords", "RCCY01Xd+58", PS4KernelService::net_unavailable, "libSceNet"},
    {"sceNetSocketClose", "45ggEzakPJQ", PS4KernelService::succeed, "libSceNet"},
    {"sceNetTerm", "cTGkc6-TBlI", PS4KernelService::succeed, "libSceNet"},
    {"sceNetPoolDestroy", "K7RlrTkI-mw", PS4KernelService::succeed, "libSceNet"},
    {"sceNetResolverDestroy", "kJlYH5uMAWI", PS4KernelService::succeed, "libSceNet"},
    {"sceNetResolverGetError", "J5i3hiLJMPk", PS4KernelService::succeed, "libSceNet"},
    {"sceNetErrnoLoc", "HQOwnfMGipQ", PS4KernelService::errno_location, "libSceNet"},
    {"sceNetInetNtop", "9vA2aW+CHuA", PS4KernelService::net_ntop, "libSceNet"},
    {"sceNetInetPton", "8Kcp5d-q1Uo", PS4KernelService::net_pton, "libSceNet"},
    // HTTP, HTTP/2 and Web API contexts open; every request fails (offline).
    {"sceHttpInit", "A9cVMUtEp4Y", PS4KernelService::net_pool, "libSceHttp"},
    {"sceHttpTerm", "Ik-KpLTlf7Q", PS4KernelService::succeed, "libSceHttp"},
    // Memory pool statistics, read at start by Call of Duty: Modern Warfare Remastered.
    {"sceHttpGetMemoryPoolStats", "16sMmVuOvgU", PS4KernelService::pool_stats, "libSceHttp"},
    {"sceHttpUriParse", "IWalAn-guFs", PS4KernelService::http_uri_parse, "libSceHttp"},
    {"sceHttpUriBuild", "5LZA+KPISVA", PS4KernelService::http_uri_build, "libSceHttp"},
    {"sceHttpUriCopy", "CR-l-yI-o7o", PS4KernelService::http_uri_copy, "libSceHttp"},
    {"sceHttpUriMerge", "3lgQ5Qk42ok", PS4KernelService::http_uri_merge, "libSceHttp"},
    {"sceHttpUriEscape", "YuOW3dDAKYc", PS4KernelService::http_uri_escape, "libSceHttp"},
    {"sceHttpUriUnescape", "thTS+57zoLM", PS4KernelService::http_uri_unescape, "libSceHttp"},
    {"sceHttpUriSweepPath", "mUU363n4yc0", PS4KernelService::http_uri_sweep, "libSceHttp"},
    {"sceHttpParseStatusLine", "Qq8SfuJJJqE", PS4KernelService::http_parse_status, "libSceHttp"},
    {"sceHttpParseResponseHeader", "hPTXo3bICzI", PS4KernelService::http_parse_header, "libSceHttp"},
    {"sceSslGetMemoryPoolStats", "-PoIzr3PEk0", PS4KernelService::pool_stats, "libSceSsl"},
    {"sceNpWebApiGetMemoryPoolStats", "3OnubUs02UM", PS4KernelService::pool_stats, "libSceNpWebApi"},
    // Called once each at start by Call of Duty: Modern Warfare Remastered, left
    // unresolved until now: the WebApi library's context (as sceHttpInit's) and
    // callbacks registered with nothing ever to report while signed out.
    {"sceNpWebApiInitialize", "G3AnLNdRBjE", PS4KernelService::net_pool, "libSceNpWebApi"},
    // Web API, version 1 (Sleeping Dogs): handles and push event filters are
    // local objects and open; a user's context, its requests and its callbacks
    // need PSN. Left unresolved, SendRequest or GetHttpStatusCode would claim
    // success without writing their results.
    {"sceNpWebApiCreateHandle", "79M-JqvvGo0", PS4KernelService::net_pool, "libSceNpWebApi"},
    {"sceNpWebApiCreatePushEventFilter", "y5Ta5JCzQHY", PS4KernelService::net_pool, "libSceNpWebApi"},
    {"sceNpWebApiCreateServicePushEventFilter", "sIFx734+xys", PS4KernelService::net_pool, "libSceNpWebApi"},
    {"sceNpWebApiCreateExtdPushEventFilter", "M2BUB+DNEGE", PS4KernelService::net_pool, "libSceNpWebApi"},
    {"sceNpWebApiTerminate", "asz3TtIqGF8", PS4KernelService::succeed, "libSceNpWebApi"},
    {"sceNpWebApiDeleteContext", "XUjdsSTTZ3U", PS4KernelService::succeed, "libSceNpWebApi"},
    {"sceNpWebApiDeleteRequest", "noQgleu+KLE", PS4KernelService::succeed, "libSceNpWebApi"},
    {"sceNpWebApiDeleteHandle", "5Mn7TYwpl30", PS4KernelService::succeed, "libSceNpWebApi"},
    {"sceNpWebApiDeletePushEventFilter", "zE+R6Rcx3W0", PS4KernelService::succeed, "libSceNpWebApi"},
    {"sceNpWebApiDeleteServicePushEventFilter", "PfQ+f6ws764", PS4KernelService::succeed, "libSceNpWebApi"},
    {"sceNpWebApiDeleteExtdPushEventFilter", "pfaJtb7SQ80", PS4KernelService::succeed, "libSceNpWebApi"},
    {"sceNpWebApiUnregisterPushEventCallback", "qK4o2656W4w", PS4KernelService::succeed, "libSceNpWebApi"},
    {"sceNpWebApiUnregisterServicePushEventCallback", "2edrkr0c-wg", PS4KernelService::succeed, "libSceNpWebApi"},
    {"sceNpWebApiUnregisterExtdPushEventCallback", "PqCY25FMzPs", PS4KernelService::succeed, "libSceNpWebApi"},
    {"sceNpWebApiUnregisterNotificationCallback", "wjYEvo4xbcA", PS4KernelService::succeed, "libSceNpWebApi"},
    {"sceNpWebApiAbortRequest", "JzhYTP2fG18", PS4KernelService::succeed, "libSceNpWebApi"},
    {"sceNpWebApiAbortHandle", "WKcm4PeyJww", PS4KernelService::succeed, "libSceNpWebApi"},
    {"sceNpWebApiSetRequestTimeout", "qWcbJkBj1Lg", PS4KernelService::succeed, "libSceNpWebApi"},
    {"sceNpWebApiSetHandleTimeout", "6g6q-g1i4XU", PS4KernelService::succeed, "libSceNpWebApi"},
    {"sceNpWebApiSetMaxConnection", "gRiilVCvfAI", PS4KernelService::succeed, "libSceNpWebApi"},
    {"sceNpWebApiCheckTimeout", "gVNNyxf-1Sg", PS4KernelService::succeed, "libSceNpWebApi"},
    {"sceNpWebApiClearAllUnusedConnection", "KQIkDGf80PQ", PS4KernelService::succeed, "libSceNpWebApi"},
    {"sceNpWebApiClearUnusedConnection", "f-pgaNSd1zc", PS4KernelService::succeed, "libSceNpWebApi"},
    {"sceNpWebApiCreateContext", "x1Y7yiYSk7c", PS4KernelService::np_signed_out, "libSceNpWebApi"},
    {"sceNpWebApiCreateContextA", "zk6c65xoyO0", PS4KernelService::np_signed_out, "libSceNpWebApi"},
    {"sceNpWebApiCreateRequest", "rdgs5Z1MyFw", PS4KernelService::np_signed_out, "libSceNpWebApi"},
    {"sceNpWebApiCreateMultipartRequest", "KBxgeNpoRIQ", PS4KernelService::np_signed_out, "libSceNpWebApi"},
    {"sceNpWebApiAddMultipartPart", "19KgfJXgM+U", PS4KernelService::np_signed_out, "libSceNpWebApi"},
    {"sceNpWebApiSetMultipartContentType", "i0dr6grIZyc", PS4KernelService::np_signed_out, "libSceNpWebApi"},
    {"sceNpWebApiAddHttpRequestHeader", "joRjtRXTFoc", PS4KernelService::np_signed_out, "libSceNpWebApi"},
    {"sceNpWebApiSendRequest", "kVbL4hL3K7w", PS4KernelService::np_signed_out, "libSceNpWebApi"},
    {"sceNpWebApiSendRequest2", "KjNeZ-29ysQ", PS4KernelService::np_signed_out, "libSceNpWebApi"},
    {"sceNpWebApiReadData", "CQtPRSF6Ds8", PS4KernelService::np_signed_out, "libSceNpWebApi"},
    {"sceNpWebApiGetHttpStatusCode", "k210oKgP80Y", PS4KernelService::np_signed_out, "libSceNpWebApi"},
    {"sceNpWebApiGetHttpResponseHeaderValue", "VwJ5L0Higg0", PS4KernelService::np_signed_out, "libSceNpWebApi"},
    {"sceNpWebApiGetHttpResponseHeaderValueLength", "743ZzEBzlV8", PS4KernelService::np_signed_out, "libSceNpWebApi"},
    {"sceNpWebApiGetErrorCode", "2qSZ0DgwTsc", PS4KernelService::np_signed_out, "libSceNpWebApi"},
    {"sceNpWebApiRegisterPushEventCallback", "PfSTDCgNMgc", PS4KernelService::np_signed_out, "libSceNpWebApi"},
    {"sceNpWebApiRegisterServicePushEventCallback", "kJQJE0uKm5w", PS4KernelService::np_signed_out, "libSceNpWebApi"},
    {"sceNpWebApiRegisterExtdPushEventCallback", "vrM02A5Gy1M", PS4KernelService::np_signed_out, "libSceNpWebApi"},
    {"sceNpWebApiRegisterExtdPushEventCallbackA", "jhXKGQJ4egI", PS4KernelService::np_signed_out, "libSceNpWebApi"},
    {"sceNpWebApiRegisterNotificationCallback", "HVgWmGIOKdk", PS4KernelService::np_signed_out, "libSceNpWebApi"},
    {"sceNpSetNpTitleId", "Ec63y59l9tw", PS4KernelService::succeed, "libSceNpManager"},
    {"sceNpNotifyPremiumFeature", "P6piso307SE", PS4KernelService::succeed, "libSceNpManager"},
    {"sceNpUnregisterStateCallbackA", "M3wFXbYQtAA", PS4KernelService::succeed, "libSceNpManager"},
    {"sceNpUnregisterGamePresenceCallback", "93dzqZmF2zM", PS4KernelService::succeed, "libSceNpManager"},
    // The system's certificates: none (offline).
    {"sceSslGetCaCerts", "TDfQqO-gMbY", PS4KernelService::ssl_ca_certs, "libSceSsl"},
    {"sceSslFreeCaCerts", "qIvLs0gYxi0", PS4KernelService::succeed, "libSceSsl"},
    // Callbacks with nothing to report while signed out, request settings and
    // presence: the remaining NpManager calls of the shadPS4 list.
    {"sceNpRegisterGamePresenceCallbackA", "KswxLxk4c1Y", PS4KernelService::succeed, "libSceNpManager"},
    {"sceNpUnregisterGamePresenceCallbackA", "aJZyCcHxzu4", PS4KernelService::succeed, "libSceNpManager"},
    {"sceNpUnregisterStateCallback", "mjjTXh+NHWY", PS4KernelService::succeed, "libSceNpManager"},
    {"sceNpUnregisterPlusEventCallback", "xViqJdDgKl0", PS4KernelService::succeed, "libSceNpManager"},
    {"sceNpUnregisterNpReachabilityStateCallback", "cRILAEvn+9M", PS4KernelService::succeed, "libSceNpManager"},
    {"sceNpSetTimeout", "-QglDeRr8D8", PS4KernelService::succeed, "libSceNpManager"},
    {"sceNpAbortRequest", "OzKvTvg3ZYU", PS4KernelService::succeed, "libSceNpManager"},
    {"sceNpSetGamePresenceOnlineA", "C0gNCiRIi4U", PS4KernelService::np_signed_out, "libSceNpManager"},
    // The internal forms of LoadModule and IsLoaded: every module is there.
    {"sceSysmoduleLoadModuleInternal", "39iV5E1HoCk", PS4KernelService::succeed, "libSceSysmodule"},
    {"sceSysmoduleIsLoadedInternal", "ynFKQ5bfGks", PS4KernelService::succeed, "libSceSysmodule"},
    // sceKernelGetProcessType(pid): ORBIS_KERNEL_PROCESS_TYPE_BIG_APP (0).
    {"sceKernelGetProcessType", "+g+UP8Pyfmo", PS4KernelService::succeed, "libkernel"},
    {"scePadGetInfo", "1Odcw19nADw", PS4KernelService::pad_info, "libScePad"},
    // Ngs2 system calls shadPS4 accepts without effect.
    {"sceNgs2SystemDestroy", "u-WrYDaJA3k", PS4KernelService::succeed, "libSceNgs2"},
    {"sceNgs2SystemLock", "gThZqM5PYlQ", PS4KernelService::succeed, "libSceNgs2"},
    {"sceNgs2SystemUnlock", "JXRC5n0RQls", PS4KernelService::succeed, "libSceNgs2"},
    {"sceNgs2SystemSetUserData", "GZB2v0XnG0k", PS4KernelService::succeed, "libSceNgs2"},
    {"sceNgs2SystemGetUserData", "4lFaRxd-aLs", PS4KernelService::ngs2_user_data, "libSceNgs2"},
    {"sceNgs2SystemSetSampleRate", "-tbc2SxQD60", PS4KernelService::succeed, "libSceNgs2"},
    {"sceNgs2SystemSetGrainSamples", "l4Q2dWEH6UM", PS4KernelService::succeed, "libSceNgs2"},
    {"sceNgs2SystemEnumRackHandles", "U-+7HsswcIs", PS4KernelService::succeed, "libSceNgs2"},
    {"sceNgs2ReportRegisterHandler", "uBIN24Tv2MI", PS4KernelService::succeed, "libSceNgs2"},
    {"sceNgs2ReportUnregisterHandler", "nPzb7Ly-VjE", PS4KernelService::succeed, "libSceNgs2"},
    {"sceVideoOutGetBufferLabelAddress", "OcQybQejHEY", PS4KernelService::video_label_address, "libSceVideoOut"},
    {"sceVideoOutSubmitChangeBufferAttribute", "IOdgHlCGU-k", PS4KernelService::video_change_attribute, "libSceVideoOut"},
    // No PlayStation Camera: none attached, the rest refused as not connected
    // (the missing-import stub answered 0, a success).
    {"sceCameraIsAttached", "p6n3Npi3YY4", PS4KernelService::succeed, "libSceCamera"},
    {"sceCameraOpen", "BHn83xrF92E", PS4KernelService::camera_not_connected, "libSceCamera"},
    {"sceCameraClose", "OMS9LlcrvBo", PS4KernelService::camera_not_connected, "libSceCamera"},
    {"sceCameraStart", "9EpRYMy7rHU", PS4KernelService::camera_not_connected, "libSceCamera"},
    {"sceCameraStop", "2G2C0nmd++M", PS4KernelService::camera_not_connected, "libSceCamera"},
    {"sceCameraGetFrameData", "mxgMmR+1Kr0", PS4KernelService::camera_not_connected, "libSceCamera"},
    {"sceCameraGetDeviceInfo", "WZpxnSAM-ds", PS4KernelService::camera_not_connected, "libSceCamera"},
    {"sceCameraGetConfig", "ZaqmGEtYuL0", PS4KernelService::camera_not_connected, "libSceCamera"},
    {"sceCameraSetConfig", "VQ+5kAqsE2Q", PS4KernelService::camera_not_connected, "libSceCamera"},
    // No Move controller: a handle, as shadPS4 gives one, then nothing
    // connected (ORBIS_MOVE_ERROR_NO_CONTROLLER_CONNECTED is 1).
    {"sceMoveInit", "j1ITE-EoJmE", PS4KernelService::succeed, "libSceMove"},
    {"sceMoveTerm", "tsZi60H4ypY", PS4KernelService::succeed, "libSceMove"},
    {"sceMoveOpen", "HzC60MfjJxU", PS4KernelService::move_open, "libSceMove"},
    {"sceMoveClose", "XX6wlxpHyeo", PS4KernelService::succeed, "libSceMove"},
    {"sceMoveReadStateLatest", "ttU+JOhShl4", PS4KernelService::answer_true, "libSceMove"},
    {"sceMoveReadStateRecent", "f2bcpK6kJfg", PS4KernelService::answer_true, "libSceMove"},
    {"sceMoveGetDeviceInfo", "GWXTyxs4QbE", PS4KernelService::answer_true, "libSceMove"},
    {"sceMoveGetExtensionPortInfo", "y5h7f8H1Jnk", PS4KernelService::answer_true, "libSceMove"},
    {"sceMoveSetLightSphere", "T8KYHPs1JE8", PS4KernelService::succeed, "libSceMove"},
    {"sceMoveResetLightSphere", "zuxWAg3HAac", PS4KernelService::succeed, "libSceMove"},
    {"sceMoveSetVibration", "IFQwtT2CeY0", PS4KernelService::succeed, "libSceMove"},
    // No VR headset.
    {"sceHmdInitialize", "K4KnH0QkT2c", PS4KernelService::succeed, "libSceHmd"},
    {"sceHmdInitialize315", "s-J66ar9g50", PS4KernelService::succeed, "libSceHmd"},
    {"sceHmdTerminate", "z-RMILqP6tE", PS4KernelService::succeed, "libSceHmd"},
    {"sceHmdOpen", "d2g5Ij7EUzo", PS4KernelService::hmd_disconnected, "libSceHmd"},
    {"sceHmdClose", "6biw1XHTSqQ", PS4KernelService::succeed, "libSceHmd"},
    {"sceHmdGetDeviceInformation", "thDt9upZlp8", PS4KernelService::hmd_device_info, "libSceHmd"},
    // Save data memory is written through and saves need no backup; another
    // title's save is not there; add-ons have no entitlement keys; PlayGo has
    // the whole game installed.
    {"sceSaveDataSyncSaveDataMemory", "wiT9jeC7xPw", PS4KernelService::succeed, "libSceSaveData"},
    {"sceSaveDataBackup", "z1JA8-iJt3k", PS4KernelService::succeed, "libSceSaveData"},
    {"sceSaveDataTransferringMount", "WAzWTZm1H+I", PS4KernelService::save_transfer_mount, "libSceSaveData"},
    {"sceAppContentGetEntitlementKey", "XTWR0UXvcgs", PS4KernelService::entitlement_key, "libSceAppContent"},
    {"scePlayGoSetToDoList", "gUPGiOQ1tmQ", PS4KernelService::succeed, "libScePlayGo"},
    // Progress bars of dialogs that finish at once (msg_open, save_dialog_open).
    {"sceMsgDialogProgressBarInc", "Gc5k1qcK4fs", PS4KernelService::succeed, "libSceMsgDialog"},
    {"sceMsgDialogProgressBarSetMsg", "6H-71OdrpXM", PS4KernelService::succeed, "libSceMsgDialog"},
    {"sceMsgDialogProgressBarSetValue", "wTpfglkmv34", PS4KernelService::succeed, "libSceMsgDialog"},
    {"sceSaveDataDialogClose", "fH46Lag88XY", PS4KernelService::succeed, "libSceSaveDataDialog"},
    {"sceSaveDataDialogProgressBarInc", "V-uEeFKARJU", PS4KernelService::succeed, "libSceSaveDataDialog"},
    {"sceSaveDataDialogProgressBarSetValue", "hay1CfTmLyA", PS4KernelService::succeed, "libSceSaveDataDialog"},
    // Signal handlers a game installs for its crash reports: accepted, never
    // called (MaxPS4 reports guest faults itself).
    {"sceKernelInstallExceptionHandler", "WkwEd3N7w0Y", PS4KernelService::succeed},
    {"sceKernelRemoveExceptionHandler", "Qhv5ARAoOEc", PS4KernelService::succeed},
    // sync(): files are written through.
    {"sync", "Y2OqwJQ3lr8", PS4KernelService::succeed},
    // Spin and yield counts of a mutex: none (0), any accepted.
    {"pthread_mutex_getspinloops_np", "x4vQj3JKKmc", PS4KernelService::optional_zero},
    {"pthread_mutex_getyieldloops_np", "OxEIUqkByy4", PS4KernelService::optional_zero},
    {"pthread_mutex_setspinloops_np", "5-ncLMtL5+g", PS4KernelService::succeed},
    {"pthread_mutex_setyieldloops_np", "frFuGprJmPc", PS4KernelService::succeed},
    {"scePadSetLightBarForTracker", "iHuOWdvQVpg", PS4KernelService::succeed, "libScePad"},
    // The clock is the iPhone's: setting it is accepted, without effect.
    {"sceRtcSetCurrentTick", "d4fHLCGmY80", PS4KernelService::succeed, "libSceRtc"},
    {"sceRtcSetCurrentNetworkTick", "qhDBtIo+auw", PS4KernelService::succeed, "libSceRtc"},
    {"sceRtcSetCurrentAdNetworkTick", "sV2tK+yOhBU", PS4KernelService::succeed, "libSceRtc"},
    {"sceRtcSetCurrentDebugNetworkTick", "VLDUPKmw5L8", PS4KernelService::succeed, "libSceRtc"},
    {"sceRtcSetConf", "fFLgmNUpChg", PS4KernelService::succeed, "libSceRtc"},
    // libSceFiber (maxps4_ps4_fiber.h): sceFiberInitialize is the SDK's inline
    // wrapper of _sceFiberInitializeImpl, as GetThreadFramePointerAddress is.
    {"_sceFiberInitializeImpl", "hVYD7Ou2pCQ", PS4KernelService::fiber_initialize, "libSceFiber"},
    {"_sceFiberInitializeWithInternalOptionImpl", "7+OJIpko9RY", PS4KernelService::fiber_initialize_option, "libSceFiber"},
    {"sceFiberOptParamInitialize", "asjUJJ+aa8s", PS4KernelService::fiber_option_initialize, "libSceFiber"},
    {"sceFiberFinalize", "JeNX5F-NzQU", PS4KernelService::fiber_finalize, "libSceFiber"},
    {"sceFiberRun", "a0LLrZWac0M", PS4KernelService::fiber_run, "libSceFiber"},
    {"sceFiberSwitch", "PFT2S-tJ7Uk", PS4KernelService::fiber_switch, "libSceFiber"},
    {"sceFiberGetSelf", "p+zLIOg27zU", PS4KernelService::fiber_get_self, "libSceFiber"},
    {"sceFiberReturnToThread", "B0ZX2hx9DMw", PS4KernelService::fiber_return, "libSceFiber"},
    {"_sceFiberAttachContextAndRun", "avfGJ94g36Q", PS4KernelService::fiber_attach_run, "libSceFiber"},
    {"_sceFiberAttachContextAndSwitch", "ZqhZFuzKT6U", PS4KernelService::fiber_attach_switch, "libSceFiber"},
    {"sceFiberGetInfo", "uq2Y5BFz0PE", PS4KernelService::fiber_get_info, "libSceFiber"},
    {"sceFiberStartContextSizeCheck", "Lcqty+QNWFc", PS4KernelService::fiber_size_check_start, "libSceFiber"},
    {"sceFiberStopContextSizeCheck", "Kj4nXMpnM8Y", PS4KernelService::fiber_size_check_stop, "libSceFiber"},
    {"sceFiberRename", "JzyT91ucGDc", PS4KernelService::fiber_rename, "libSceFiber"},
    {"_sceFiberGetThreadFramePointerAddress", "0dy4JtMUcMQ", PS4KernelService::fiber_frame_pointer, "libSceFiber"},
    {"sceHttpsSetSslCallback", "htyBOoWeS58", PS4KernelService::succeed, "libSceHttp"},
    {"sceNpRegisterStateCallback", "VfRSmPmj8Q8", PS4KernelService::succeed, "libSceNpManager"},
    {"sceNpRegisterPlusEventCallback", "GImICnh+boA", PS4KernelService::succeed, "libSceNpManager"},
    {"sceNpRegisterGamePresenceCallback", "uFJpaKNBAj4", PS4KernelService::succeed, "libSceNpManager"},
    {"sceNetGetMemoryPoolStats", "rMyh97BU5pY", PS4KernelService::pool_stats, "libSceNet"},
    {"sceNetEpollCreate", "SF47kB2MNTo", PS4KernelService::net_epoll_create, "libSceNet"},
    {"sceNetEpollControl", "ZVw46bsasAk", PS4KernelService::net_epoll_control, "libSceNet"},
    {"sceNetEpollWait", "drjIbDbA7UQ", PS4KernelService::net_epoll_wait, "libSceNet"},
    {"sceNetEpollAbort", "w21YgGGNtBk", PS4KernelService::net_epoll_abort, "libSceNet"},
    {"sceNetEpollDestroy", "Inp1lfL+Jdw", PS4KernelService::net_epoll_destroy, "libSceNet"},
    {"sceHttpDeleteTemplate", "4I8vEpuEhZ8", PS4KernelService::succeed, "libSceHttp"},
    {"sceHttpDeleteConnection", "P6A3ytpsiYc", PS4KernelService::succeed, "libSceHttp"},
    {"sceHttpDeleteRequest", "qe7oZ+v4PWA", PS4KernelService::succeed, "libSceHttp"},
    {"sceHttpAbortRequest", "hvG6GfBMXg8", PS4KernelService::succeed, "libSceHttp"},
    {"sceHttpCreateTemplate", "0gYjPTR-6cY", PS4KernelService::net_unavailable, "libSceHttp"},
    {"sceHttpCreateConnectionWithURL", "qgxDBjorUxs", PS4KernelService::net_unavailable, "libSceHttp"},
    {"sceHttpCreateRequestWithURL", "Aeu5wVKkF9w", PS4KernelService::net_unavailable, "libSceHttp"},
    {"sceHttpAddRequestHeader", "EY28T2bkN7k", PS4KernelService::net_unavailable, "libSceHttp"},
    {"sceHttpSendRequest", "1e2BNwI-XzE", PS4KernelService::net_unavailable, "libSceHttp"},
    {"sceHttpReadData", "P5pdoykPYTk", PS4KernelService::net_unavailable, "libSceHttp"},
    // The other ways to make a connection or request, and to wait on one: unavailable too
    // (unbound, they returned 0, a valid-looking id with nothing behind it).
    {"sceHttpCreateConnection", "Kiwv9r4IZCc", PS4KernelService::net_unavailable, "libSceHttp"},
    {"sceHttpCreateRequest", "tsGVru3hCe8", PS4KernelService::net_unavailable, "libSceHttp"},
    {"sceHttpCreateRequest2", "rGNm+FjIXKk", PS4KernelService::net_unavailable, "libSceHttp"},
    {"sceHttpCreateRequestWithURL2", "Cnp77podkCU", PS4KernelService::net_unavailable, "libSceHttp"},
    {"sceHttpCreateEpoll", "6381dWF+xsQ", PS4KernelService::net_unavailable, "libSceHttp"},
    {"sceHttpWaitRequest", "qISjDHrxONc", PS4KernelService::net_unavailable, "libSceHttp"},
    {"sceHttpGetAllResponseHeaders", "aCYPMSUIaP8", PS4KernelService::net_unavailable, "libSceHttp"},
    {"sceHttpGetStatusCode", "0a2TBNfE3BU", PS4KernelService::net_unavailable, "libSceHttp"},
    {"sceHttpGetResponseContentLength", "yuO2H2Uvnos", PS4KernelService::net_unavailable, "libSceHttp"},
    {"sceHttpSetRequestContentLength", "PTiFIUxCpJc", PS4KernelService::net_unavailable, "libSceHttp"},
    {"sceHttp2Init", "3JCe3lCbQ8A", PS4KernelService::net_pool, "libSceHttp2"},
    {"sceHttp2Term", "YiBUtz-pGkc", PS4KernelService::succeed, "libSceHttp2"},
    {"sceHttp2DeleteTemplate", "pDom5-078DA", PS4KernelService::succeed, "libSceHttp2"},
    {"sceHttp2DeleteRequest", "c8D9qIjo8EY", PS4KernelService::succeed, "libSceHttp2"},
    {"sceHttp2CreateTemplate", "+wCt7fCijgk", PS4KernelService::net_unavailable, "libSceHttp2"},
    {"sceHttp2CreateRequestWithURL", "mmyOCxQMVYQ", PS4KernelService::net_unavailable, "libSceHttp2"},
    {"sceHttp2AddRequestHeader", "nrPfOE8TQu0", PS4KernelService::net_unavailable, "libSceHttp2"},
    {"sceHttp2SendRequestAsync", "A+NVAFu4eCg", PS4KernelService::net_unavailable, "libSceHttp2"},
    {"sceHttp2ReadDataAsync", "bGN-6zbo7ms", PS4KernelService::net_unavailable, "libSceHttp2"},
    {"sceHttp2WaitAsync", "MOp-AUhdfi8", PS4KernelService::net_unavailable, "libSceHttp2"},
    {"sceHttp2GetStatusCode", "9XYJwCf3lEA", PS4KernelService::net_unavailable, "libSceHttp2"},
    {"sceHttp2GetAllResponseHeaders", "-rdXUi2XW90", PS4KernelService::net_unavailable, "libSceHttp2"},
    {"sceNpWebApi2Initialize", "+o9816YQhqQ", PS4KernelService::net_pool, "libSceNpWebApi2"},
    {"sceNpWebApi2Terminate", "bEvXpcEk200", PS4KernelService::succeed, "libSceNpWebApi2"},
    {"sceNpWebApi2DeleteUserContext", "9X9+cneTGUU", PS4KernelService::succeed, "libSceNpWebApi2"},
    {"sceNpWebApi2DeleteRequest", "vvzWO-DvG1s", PS4KernelService::succeed, "libSceNpWebApi2"},
    {"sceNpWebApi2PushEventDeleteFilter", "KJdPcOGmK58", PS4KernelService::succeed, "libSceNpWebApi2"},
    {"sceNpWebApi2PushEventDeleteHandle", "fIATVMo4Y1w", PS4KernelService::succeed, "libSceNpWebApi2"},
    {"sceNpWebApi2PushEventDeletePushContext", "QafxeZM3WK4", PS4KernelService::succeed, "libSceNpWebApi2"},
    {"sceNpWebApi2PushEventUnregisterCallback", "hOnIlcGrO6g", PS4KernelService::succeed, "libSceNpWebApi2"},
    {"sceNpWebApi2PushEventUnregisterPushContextCallback", "PmyrbbJSFz0", PS4KernelService::succeed, "libSceNpWebApi2"},
    {"sceNpWebApi2AddWebTraceTag", "MgsTa76wlEk", PS4KernelService::succeed, "libSceNpWebApi2"},
    {"sceNpWebApi2CreateUserContext", "sk54bi6FtYM", PS4KernelService::np_signed_out, "libSceNpWebApi2"},
    {"sceNpWebApi2CreateRequest", "3EI-OSJ65Xc", PS4KernelService::np_signed_out, "libSceNpWebApi2"},
    {"sceNpWebApi2AddHttpRequestHeader", "egOOvrnF6mI", PS4KernelService::np_signed_out, "libSceNpWebApi2"},
    {"sceNpWebApi2SendRequest", "lQOCF84lvzw", PS4KernelService::np_signed_out, "libSceNpWebApi2"},
    {"sceNpWebApi2ReadData", "OOY9+ObfKec", PS4KernelService::np_signed_out, "libSceNpWebApi2"},
    {"sceNpWebApi2GetHttpResponseHeaderValue", "hksbskNToEA", PS4KernelService::np_signed_out, "libSceNpWebApi2"},
    {"sceNpWebApi2PushEventCreateFilter", "MsaFhR+lPE4", PS4KernelService::np_signed_out, "libSceNpWebApi2"},
    {"sceNpWebApi2PushEventCreateHandle", "WV1GwM32NgY", PS4KernelService::np_signed_out, "libSceNpWebApi2"},
    {"sceNpWebApi2PushEventCreatePushContext", "NNVf18SlbT8", PS4KernelService::np_signed_out, "libSceNpWebApi2"},
    {"sceNpWebApi2PushEventRegisterCallback", "fY3QqeNkF8k", PS4KernelService::np_signed_out, "libSceNpWebApi2"},
    {"sceNpWebApi2PushEventRegisterPushContextCallback", "lxtHJMwBsaU", PS4KernelService::np_signed_out, "libSceNpWebApi2"},
    {"sceNpWebApi2PushEventStartPushContextCallback", "AAj9X+4aGYA", PS4KernelService::np_signed_out, "libSceNpWebApi2"},
    {"sceSslInit", "hdpVEUDFW3s", PS4KernelService::net_pool, "libSceSsl"},
    {"sceSslTerm", "0K1yQ6Lv-Yc", PS4KernelService::succeed, "libSceSsl"},
    {"sceNetCtlGetResult", "0cBgduPRR+M", PS4KernelService::netctl_info, "libSceNetCtl"},
    // Voice chat: no microphone, so no port opens.
    {"sceVoiceInit", "9TrhuGzberQ", PS4KernelService::succeed, "libSceVoice"},
    {"sceVoiceEnd", "Oo0S5PH7FIQ", PS4KernelService::succeed, "libSceVoice"},
    {"sceVoiceStart", "54phPH2LZls", PS4KernelService::succeed, "libSceVoice"},
    {"sceVoiceStop", "Ao2YNSA7-Qo", PS4KernelService::succeed, "libSceVoice"},
    {"sceVoiceDeletePort", "b7kJI+nx2hg", PS4KernelService::succeed, "libSceVoice"},
    {"sceVoiceSetVolume", "QBFoAIjJoXQ", PS4KernelService::succeed, "libSceVoice"},
    {"sceVoiceDisconnectIPortFromOPort", "ajVj3QG2um4", PS4KernelService::succeed, "libSceVoice"},
    {"sceVoiceCreatePort", "nXpje5yNpaE", PS4KernelService::net_unavailable, "libSceVoice"},
    {"sceVoiceConnectIPortToOPort", "oV9GAdJ23Gw", PS4KernelService::net_unavailable, "libSceVoice"},
    {"sceVoiceGetPortInfo", "CrLqDwWLoXM", PS4KernelService::net_unavailable, "libSceVoice"},
    {"sceVoiceReadFromOPort", "cQ6DGsQEjV4", PS4KernelService::net_unavailable, "libSceVoice"},
    {"sceVoiceWriteToIPort", "YeJl6yDlhW0", PS4KernelService::net_unavailable, "libSceVoice"},
    {"sceNpCheckCallback", "3Zl8BePTh9Y", PS4KernelService::succeed, "libSceNpManager"},
    {"sceNpNotifyPlusFeature", "Gaxrp3EWY-M", PS4KernelService::succeed, "libSceNpManager"},
    {"sceNpRegisterNpReachabilityStateCallback", "hw5KNqAAels", PS4KernelService::succeed, "libSceNpManager"},
    {"sceNpRegisterStateCallbackA", "qQJfO8HAiaY", PS4KernelService::succeed, "libSceNpManager"},
    {"sceNpSetContentRestriction", "A2CQ3kgSopQ", PS4KernelService::succeed, "libSceNpManager"},
    {"sceNpGetParentalControlInfoA", "m9L3O6yst-U", PS4KernelService::np_signed_out, "libSceNpManager"},
    // Game intents (activities started from the system menu): none arrives.
    {"sceNpGameIntentInitialize", "m87BHxt-H60", PS4KernelService::succeed, "libSceNpGameIntent"},
    {"sceNpGameIntentTerminate", "0HBYxYAjmf0", PS4KernelService::succeed, "libSceNpGameIntent"},
    {"sceNpGameIntentReceiveIntent", "jEIXUAr9XE8", PS4KernelService::np_signed_out, "libSceNpGameIntent"},
    {"sceNpGameIntentGetPropertyValueString", "rPl0INNc-M8", PS4KernelService::np_signed_out, "libSceNpGameIntent"},
    {"sceNpAuthCreateRequest", "6bwFkosYRQg", PS4KernelService::np_create_request, "libSceNpAuth"},
    {"sceNpAuthDeleteRequest", "H8wG9Bk-nPc", PS4KernelService::succeed, "libSceNpAuth"},
    {"sceNpAuthGetAuthorizationCodeV3", "KI4dHLlTNl0", PS4KernelService::np_signed_out, "libSceNpAuth"},
    // The store and the PlayGo dialog finish at once, like message dialogs.
    {"sceNpCommerceDialogInitialize", "0aR2aWmQal4", PS4KernelService::msg_init, "libSceNpCommerce"},
    {"sceNpCommerceDialogOpen", "DfSCDRA3EjY", PS4KernelService::msg_open, "libSceNpCommerce"},
    {"sceNpCommerceDialogUpdateStatus", "LR5cwFMMCVE", PS4KernelService::msg_status, "libSceNpCommerce"},
    {"sceNpCommerceDialogGetResult", "r42bWcQbtZY", PS4KernelService::msg_result, "libSceNpCommerce"},
    {"sceNpCommerceDialogTerminate", "m-I92Ab50W8", PS4KernelService::msg_term, "libSceNpCommerce"},
    {"scePlayGoDialogInitialize", "fECamTJKpsM", PS4KernelService::msg_init, "libScePlayGoDialog"},
    {"scePlayGoDialogOpen", "kHd72ukqbxw", PS4KernelService::msg_open, "libScePlayGoDialog"},
    {"scePlayGoDialogUpdateStatus", "Yb60K7BST48", PS4KernelService::msg_status, "libScePlayGoDialog"},
    {"scePlayGoDialogGetResult", "wx9TDplJKB4", PS4KernelService::msg_result, "libScePlayGoDialog"},
    {"scePlayGoDialogTerminate", "okgIGdr5Iz0", PS4KernelService::msg_term, "libScePlayGoDialog"},
    // No on-screen keyboard: the IME dialog does not open.
    // The on-screen keyboard dialog, accepted at once as the other dialogs are.
    {"sceImeDialogInit", "NUeBrN7hzf0", PS4KernelService::ime_dialog_init, "libSceImeDialog"},
    {"sceImeDialogGetResult", "x01jxu+vxlc", PS4KernelService::ime_dialog_result, "libSceImeDialog"},
    {"sceImeDialogGetStatus", "IADmD4tScBY", PS4KernelService::ime_dialog_status, "libSceImeDialog"},
    {"sceImeDialogTerm", "gyTyVn+bXMw", PS4KernelService::ime_dialog_term, "libSceImeDialog"},
    {"sceImeDialogAbort", "oBmw4xrmfKs", PS4KernelService::ime_dialog_abort, "libSceImeDialog"},
    {"sceImeDialogForceClose", "bX4H+sxPI-o", PS4KernelService::ime_dialog_abort, "libSceImeDialog"},
    // GPU debugging, validation and resource registration: off and empty.
    {"sceGnmDebugHardwareStatus", "qpGITzPE+Zc", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmDisableMipStatsReport", "HHo1BAljZO8", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmDriverCaptureInProgress", "TLV4mswiZ4A", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmDriverTraceInProgress", "R6z1xM3pW-w", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmDriverTriggerCapture", "d88anrgNoKY", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmRequestMipStatsReportAndReset", "f85orjx7qts", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmSetupMipStatsReport", "+xuDhxlWRPg", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmSetWaveLimitMultipliers", "XiyzNZ9J4nQ", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmValidateDisableDiagnostics", "SXw4dZEkgpA", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmValidateDisableDiagnostics2", "BgM3t3LvcNk", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmValidateDispatchCommandBuffers", "qGP74T5OWJc", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmValidateDrawCommandBuffers", "hsZPf1lON7E", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmValidateGetDiagnosticInfo", "RX7XCNSaL6I", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmValidateGetDiagnostics", "5SHGNwLXBV4", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmValidateGetVersion", "HzMN7ANqYEc", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmValidateOnSubmitEnabled", "rTIV11nMQuM", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmValidateResetState", "MBMa6EFu4Ko", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmValidationRegisterMemoryCheckCallback", "Q7t4VEYLafI", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceRazorCaptureImmediate", "u9YKpRRHe-M", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceRazorIsLoaded", "f33OrruQYbM", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmSetResourceRegistrationUserMemory", "q-qhDxP67Hg", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmQueryResourceRegistrationUserMemoryRequirements", "6IMbpR7nTzA", PS4KernelService::gnm_debug_failure, "libSceGnmDriver"},
    {"sceGnmSetResourceUserData", "K3BKBBYKUSE", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmGetGpuBlockStatus", "oL4hGI1PMpw", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmGetLastWaitedAddress", "iFirFzgYsvw", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmGetEqTimeStamp", "H7-fgvEutM0", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmGetProtectionFaultTimeStamp", "fzJdEihTFV4", PS4KernelService::succeed, "libSceGnmDriver"},
    {"sceGnmFindResourcesPublic", "4Mv9OXypBG8", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmGetOwnerName", "QJjPjlmPAL0", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmGetResourceBaseAddressAndSizeInBytes", "4PKnYXOhcx4", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmGetResourceName", "O0S96YnD04U", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmGetResourceShaderGuid", "UBv7FkVfzcQ", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmGetResourceType", "bdqdvIkLPIU", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmGetResourceUserData", "UoBuWAhKk7U", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmGetShaderProgramBaseAddress", "nEyFbYUloIM", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmGetPhysicalCounterFromVirtualized", "dewXw5roLs0", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmGetTheTessellationFactorRingBufferBaseAddress", "ln33zjBrfjk", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmLogicalCuIndexToPhysicalCuIndex", "26PM5Mzl8zc", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmLogicalCuMaskToPhysicalCuMask", "RU74kek-N0c", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmLogicalTcaUnitToPhysical", "Kl0Z3LH07QI", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmDrawIndexIndirectCountMulti", "thbPcG7E7qk", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmDrawIndirectCountMulti", "cUCo8OvArrw", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmDrawIndexMultiInstanced", "jHdPvIzlpKc", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmDrawOpaqueAuto", "stDSYW2SBVM", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmRequestFlipAndSubmitDone", "gObODli-OH8", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    {"sceGnmRequestFlipAndSubmitDoneForWorkload", "6YRHhh5mHCs", PS4KernelService::gnm_unsupported, "libSceGnmDriver"},
    // Data objects, filled by PS4Libkernel::initialize_data. "MaxPS4errno" is
    // engine-internal (no game imports it): the per-thread errno cells.
    {"__stack_chk_guard", "f7uOxY9mM1U", PS4KernelService::stack_chk_guard, "libkernel", false, false, 8},
    {"__progname", "djxxOmW6-aw", PS4KernelService::progname, "libkernel", false, false, 64},
    {"(errno table)", "MaxPS4errno", PS4KernelService::errno_table, "libkernel", false, false,
        uint32_t(PS4Threads::thread_limit * 8)}
};
uint64_t monotonic_us() {
    timespec t{};
    if (::clock_gettime(CLOCK_MONOTONIC, &t) != 0) return 0;
    return uint64_t(t.tv_sec) * 1000000 + uint64_t(t.tv_nsec) / 1000;
}
class HostFD {
public:
    explicit HostFD(int fd) : fd(fd) {}
    ~HostFD() { if (fd >= 0) ::close(fd); }
    HostFD(const HostFD&) = delete;
    HostFD& operator=(const HostFD&) = delete;
    int fd;
};
// A deadline from a guest timespec: absolute on CLOCK_REALTIME, or relative.
// Far deadlines (INT64_MAX seconds) are capped to a day from now.
Error timespec_deadline(PS4GuestMemory& memory, uint64_t address, bool relative,
                        std::chrono::system_clock::time_point& deadline) {
    uint8_t spec[16];
    if (!address || !memory.read(address, spec, sizeof(spec))) return fault;
    const int64_t seconds = int64_t(get_le(spec, 8)), nanos = int64_t(get_le(spec + 8, 8));
    if (nanos < 0 || nanos >= 1000000000) return inval;
    const auto now = std::chrono::system_clock::now();
    const auto cap = now + std::chrono::hours(24);
    if (relative) {
        deadline = seconds < 0 ? now : seconds >= 86400 ? cap :
            now + std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds(seconds) + std::chrono::nanoseconds(nanos));
        return ok;
    }
    const int64_t capSeconds = std::chrono::duration_cast<std::chrono::seconds>(cap.time_since_epoch()).count();
    deadline = seconds < 0 ? now : seconds >= capSeconds ? cap :
        std::chrono::system_clock::time_point(std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::seconds(seconds) + std::chrono::nanoseconds(nanos)));
    return ok;
}
}
const PS4KernelExport* libkernel_exports(size_t& count) {
    count = sizeof(bindings) / sizeof(bindings[0]);
    return bindings;
}
PS4KernelService resolve_libkernel(std::string_view symbol, std::string_view library,
                                   std::string_view module, uint32_t version) {
    // A binding's library names its module too (libkernel/libkernel).
    if (version != 1 || library != module) return PS4KernelService::unresolved;
    const std::string_view owner = library == "libScePosix" ? std::string_view("libkernel") : library;
    for (const auto& binding : bindings)
        if (owner == binding.library && (symbol == binding.name || symbol == binding.nid)) return binding.service;
    return PS4KernelService::unresolved;
}
PS4Libkernel::PS4Libkernel(PS4GuestMemory& memory, PS4VirtualMemory* dynamic)
    : memory_(memory), dynamic_(dynamic), threads_(memory), videoout_(memory, threads_), user_service_(memory), pad_(memory), audio_(memory, threads_), audio3d_(memory, audio_), fibers_(memory), font_(memory), ajm_(memory), gnm_(memory), graphics_(memory), started_us_(monotonic_us()) {
    // libSceFont's handles live in pages of the process; its font files are
    // the game's (sceFontOpenFontFile), read whole.
    font_.set_mapper([this](uint64_t size) {
        std::lock_guard<std::mutex> guard(lock_);
        uint64_t at = 0;
        return dynamic_ && !dynamic_->place(0, size, 0, 3, false, at) ? at : 0;
    });
    font_.set_reader([this](uint64_t path, std::vector<uint8_t>& data) { return read_file(path, data, 64u << 20); });
}
// A whole game file at a guest path, at most `limit` bytes.
bool PS4Libkernel::read_file(uint64_t path, std::vector<uint8_t>& data, size_t limit) {
    std::lock_guard<std::mutex> guard(lock_);
    size_t mount = 0;
    char relative[PS4KernelPath::max_path], leaf[PS4KernelPath::max_path];
    Error e = resolve(path, mount, relative);
    if (e) return false;
    HostFD directory(parent(mount, relative, leaf, e));
    if (directory.fd < 0) return false;
    HostFD file(::openat(directory.fd, leaf, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    struct ::stat info{};
    if (file.fd < 0 || ::fstat(file.fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0 ||
        uint64_t(info.st_size) > limit)
        return false;
    data.resize(size_t(info.st_size));
    size_t done = 0;
    while (done < data.size()) {
        const ssize_t got = ::pread(file.fd, data.data() + done, data.size() - done, off_t(done));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return false;
        done += size_t(got);
    }
    return true;
}
bool PS4Libkernel::read_text(uint64_t address, size_t limit, std::string& text) const {
    text.clear();
    char chunk[256];
    while (text.size() <= limit && address <= UINT64_MAX - text.size() - sizeof chunk) {
        // Whole chunks, byte by byte where one would cross the end of a mapping.
        if (memory_.read(address + text.size(), chunk, sizeof chunk)) {
            const auto* end = static_cast<const char*>(std::memchr(chunk, 0, sizeof chunk));
            text.append(chunk, end ? size_t(end - chunk) : sizeof chunk);
            if (end) return text.size() <= limit;
            continue;
        }
        char one = 0;
        if (!memory_.read(address + text.size(), &one, 1)) return false;
        if (!one) return true;
        text.push_back(one);
    }
    return false;
}
// libSceHttp's URI and response helpers: the parsing in maxps4_ps4_http_uri.h,
// guest strings read in, results written out. A parsed element's strings
// live in the caller's pool, one after the other with their NULs.
int64_t PS4Libkernel::http(PS4KernelService service, const PS4KernelCall& c) {
    using S = PS4KernelService;
    namespace h = maxps4::http;
    constexpr size_t limit = 0x10000;
    auto put64 = [&](uint64_t at, uint64_t value) { uint8_t b[8]; put_le(b, 0, value, 8); return memory_.write(at, b, 8); };
    auto put32 = [&](uint64_t at, uint32_t value) { uint8_t b[4]; put_le(b, 0, value, 4); return memory_.write(at, b, 4); };
    auto store = [&](const h::Uri& uri, uint64_t out, uint64_t pool, uint64_t prepare) -> int64_t {
        if (prepare < h::pool_size(uri)) return h::out_of_memory;
        std::vector<uint8_t> bytes;
        uint8_t element[h::element_size]{};
        element[0] = uri.opaque ? 1 : 0;
        const std::string* fields[7] = {&uri.scheme, &uri.username, &uri.password, &uri.hostname, &uri.path, &uri.query, &uri.fragment};
        for (size_t k = 0; k < 7; ++k) {
            put_le(element, 8 + 8 * k, pool + bytes.size(), 8);
            bytes.insert(bytes.end(), fields[k]->begin(), fields[k]->end());
            bytes.push_back(0);
        }
        put_le(element, 64, uri.port, 2);
        return memory_.write(pool, bytes.data(), bytes.size()) && memory_.write(out, element, sizeof element) ? 0 : kernel_error(fault);
    };
    auto load = [&](uint64_t at, h::Uri& uri) {
        uint8_t element[h::element_size];
        if (!memory_.read(at, element, sizeof element)) return false;
        uri.opaque = element[0] != 0;
        std::string* fields[7] = {&uri.scheme, &uri.username, &uri.password, &uri.hostname, &uri.path, &uri.query, &uri.fragment};
        for (size_t k = 0; k < 7; ++k) {
            const uint64_t text = get_le(element + 8 + 8 * k, 8);
            if (text && !read_text(text, limit, *fields[k])) return false;
        }
        uri.port = uint16_t(get_le(element + 64, 2));
        return true;
    };
    // A result string and its NUL: its size to `require`, the bytes to `out` if given.
    auto answer = [&](const std::string& text, uint64_t out, uint64_t require, uint64_t prepare) -> int64_t {
        if (require && !put64(require, text.size() + 1)) return kernel_error(fault);
        if (!out) return 0;
        if (prepare < text.size() + 1) return h::out_of_memory;
        return memory_.write(out, text.c_str(), text.size() + 1) ? 0 : kernel_error(fault);
    };
    std::string first, second;
    switch (service) {
    // sceHttpUriParse(out, uri, pool, require, prepare): with no out or pool,
    // the pool's size only.
    case S::http_uri_parse: {
        if (!c.rsi) return h::invalid_url;
        const bool write = c.rdi && c.rdx;
        if (!write && !c.rcx) return h::invalid_value;
        if (!read_text(c.rsi, limit, first)) return h::invalid_url;
        h::Uri uri;
        if (const int32_t e = h::parse(first, uri)) return e;
        if (c.rcx && !put64(c.rcx, h::pool_size(uri))) return kernel_error(fault);
        return write ? store(uri, c.rdi, c.rdx, c.r8) : 0;
    }
    // sceHttpUriCopy(out, element, pool, require, prepare).
    case S::http_uri_copy: {
        if (!c.rsi) return h::invalid_url;
        const bool write = c.rdi && c.rdx;
        if (!write && !c.rcx) return h::invalid_value;
        h::Uri uri;
        if (!load(c.rsi, uri)) return kernel_error(fault);
        if (c.rcx && !put64(c.rcx, h::pool_size(uri))) return kernel_error(fault);
        return write ? store(uri, c.rdi, c.rdx, c.r8) : 0;
    }
    // sceHttpUriBuild(out, require, prepare, element, option).
    case S::http_uri_build: {
        if (!c.rcx) return h::invalid_url;
        if (!c.rdi && !c.rsi) return h::invalid_value;
        h::Uri uri;
        if (!load(c.rcx, uri)) return kernel_error(fault);
        return answer(h::build(uri, uint32_t(c.r8)), c.rdi, c.rsi, c.rdx);
    }
    // sceHttpUriMerge(out, url, relative, require, prepare, option).
    case S::http_uri_merge: {
        if (!c.rsi || !c.rdx) return h::invalid_url;
        if (!c.rdi && !c.rcx) return h::invalid_value;
        if (!read_text(c.rsi, limit, first) || !read_text(c.rdx, limit, second)) return h::invalid_url;
        std::string merged;
        if (const int32_t e = h::merge(first, second, merged)) return e;
        return answer(merged, c.rdi, c.rcx, c.r8);
    }
    // sceHttpUriEscape / Unescape(out, require, prepare, in).
    case S::http_uri_escape:
    case S::http_uri_unescape:
        if (!c.rcx) return h::invalid_value;
        if (!read_text(c.rcx, limit, first)) return kernel_error(fault);
        return answer(service == S::http_uri_escape ? h::escape(first) : h::unescape(first), c.rdi, c.rsi, c.rdx);
    // sceHttpUriSweepPath(out, path, size): `size` counts the path's NUL.
    case S::http_uri_sweep: {
        if (!c.rdx) return 0;
        if (!c.rdi || !c.rsi || c.rdx > limit) return h::invalid_value;
        first.assign(size_t(c.rdx - 1), '\0');
        if (!first.empty() && !memory_.read(c.rsi, first.data(), first.size())) return kernel_error(fault);
        first.resize(std::strlen(first.c_str()));
        const std::string swept = h::sweep_path(first);
        return memory_.write(c.rdi, swept.c_str(), swept.size() + 1) ? 0 : kernel_error(fault);
    }
    // sceHttpParseStatusLine(line, length, major*, minor*, code*, reason**,
    // reason length* on the stack): the bytes of the line, its '\n' included.
    case S::http_parse_status: {
        if (!c.rdi) return h::parse_invalid_response;
        uint8_t seventh[8]{};
        const uint64_t reason_length = c.rsp && memory_.read(c.rsp + 8, seventh, sizeof seventh) ? get_le(seventh, 8) : 0;
        if (!c.rdx || !c.rcx || !c.r8 || !c.r9 || !reason_length) return h::parse_invalid_value;
        first.assign(size_t(std::min<uint64_t>(c.rsi, limit)), '\0');
        if (!first.empty() && !memory_.read(c.rdi, first.data(), first.size())) return kernel_error(fault);
        h::StatusLine line;
        const int64_t consumed = h::parse_status_line(first, line);
        if (!put32(c.rdx, uint32_t(consumed < 0 ? 0 : line.major)) || !put32(c.rcx, uint32_t(consumed < 0 ? 0 : line.minor)))
            return kernel_error(fault);
        if (consumed < 0) return consumed;
        if (!put32(c.r8, uint32_t(line.code)) || !put64(c.r9, c.rdi + line.reason) || !put64(reason_length, line.reason_length))
            return kernel_error(fault);
        return consumed;
    }
    // sceHttpParseResponseHeader(header, length, field, value**, value length*).
    case S::http_parse_header: {
        if (!c.rdi) return h::parse_invalid_response;
        if (!c.rdx || !c.rcx || !c.r8) return h::parse_invalid_value;
        if (!read_text(c.rdx, 0xfff, second)) return h::parse_invalid_value;
        first.assign(size_t(std::min<uint64_t>(c.rsi, limit)), '\0');
        if (!first.empty() && !memory_.read(c.rdi, first.data(), first.size())) return kernel_error(fault);
        h::HeaderValue value;
        const int64_t end = h::parse_response_header(first, second, value);
        if (end < 0) return end;
        if (!put64(c.rcx, value.present ? c.rdi + value.at : 0) || !put64(c.r8, value.length)) return kernel_error(fault);
        return end;
    }
    default: return kernel_error(nosys);
    }
}
PS4Libkernel::~PS4Libkernel() {
    reset();
}
void PS4Libkernel::close_files() {
    for (auto& file : files_) { if (file.fd >= 0) ::close(file.fd); file = File{}; }
}
void PS4Libkernel::reset() {
    // Threads still waiting at a barrier go on (the game is stopping).
    barrier_epoch_.fetch_add(1);
    { std::lock_guard<std::mutex> guard(barriers_lock_); barriers_.clear(); }
    {
        std::lock_guard<std::mutex> guard(audio_in_lock_);
        audio_in_ports_ = {};
    }
    mice_open_.store(0);
    {
        std::lock_guard<std::mutex> guard(zlib_lock_);
        zlib_ready_ = false;
        zlib_finished_.clear();
        zlib_results_.clear();
        zlib_next_ = 1;
        ++zlib_epoch_;
    }
    zlib_finished_cv_.notify_all();
    std::lock_guard<std::mutex> guard(lock_);
    close_files();
    for (auto& mount : mounts_) {
        if (mount.root >= 0) { ::close(mount.root); mount.root = -1; }
        if (mount.overlay >= 0) { ::close(mount.overlay); mount.overlay = -1; }
    }
    videoout_.reset();
    user_service_.reset();
    pad_.reset();
    audio3d_.reset();
    fibers_.reset();
    { std::lock_guard<std::mutex> cleanups(cleanups_lock_); cleanups_.clear(); }
    { std::lock_guard<std::mutex> speakers(speaker_arrays_lock_); speaker_arrays_.clear(); }
    font_.reset();
    audio_.reset();
    graphics_.reset();
    if (dynamic_) dynamic_->reset();
    threads_.reset();
    errno_table_ = errno_table_size_ = process_param_ = heap_trace_ = video_labels_ = 0;
    console_.clear();
    compute_.fill({});
    save_root_.clear(); save_dir_.clear(); save_dialog_status_ = msg_dialog_status_ = error_dialog_status_ = ime_dialog_status_ = ime_dialog_end_ = 0; sandbox_word_ = 0; system_language_ = 1; addcont_.clear(); modules_.clear();
    direct_.clear();
    {
        std::lock_guard<std::mutex> epoll_guard(epoll_lock_);
        epolls_.clear();
    }
    started_us_ = monotonic_us();
}
int64_t PS4Libkernel::mount(const char* guest, const char* directory) {
    std::lock_guard<std::mutex> guard(lock_);
    if (!guest || !directory || !*directory) return kernel_error(inval);
    const auto target = std::find_if(mounts_.begin(), mounts_.end(),
        [guest](const Mount& m) { return !std::strcmp(m.prefix, guest); });
    if (target == mounts_.end()) return kernel_error(inval);
    const int fd = ::open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return kernel_error(host_error(errno));
    close_files();
    if (target->root >= 0) ::close(target->root);
    if (target->overlay >= 0) { ::close(target->overlay); target->overlay = -1; }
    target->root = fd;
    return 0;
}
int64_t PS4Libkernel::mount_app0_update(const char* directory) {
    std::lock_guard<std::mutex> guard(lock_);
    if (!directory || !*directory || mounts_[0].root < 0) return kernel_error(inval);
    const int fd = ::open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return kernel_error(host_error(errno));
    if (mounts_[0].overlay >= 0) ::close(mounts_[0].overlay);
    mounts_[0].overlay = fd;
    return 0;
}
int64_t PS4Libkernel::set_savedata_root(const char* directory) {
    std::lock_guard<std::mutex> guard(lock_);
    if (!directory || !*directory) return kernel_error(inval);
    save_root_ = directory;
    return 0;
}
namespace {
int64_t save_error(uint32_t code) { return signed32(0x809f0000U | code); }
constexpr uint32_t save_parameter = 0, save_busy = 3, save_not_mounted = 4, save_exists = 7, save_not_found = 8;
}
// sceSaveDataMount2(const OrbisSaveDataMount2*, OrbisSaveDataMountResult*):
// userId@0, dirName pointer@8 (char[32]), blocks@16, mountMode@24; the result
// is mountPoint char[16]@0, requiredBlocks@16, mountStatus@28 (1 = created).
// Only /savedata0 exists; its directory is opened without closing the game's
// other descriptors (a remount through mount() would close them all).
int64_t PS4Libkernel::save_mount(uint64_t request, uint64_t result, bool v1) {
    constexpr uint32_t read_only = 1, read_write = 2, create = 4, create2 = 32;
    uint8_t wire[48];
    if (!request || !result || !memory_.read(request, wire, v1 ? 48 : 32)) return save_error(save_parameter);
    const uint32_t mode = uint32_t(get_le(wire + (v1 ? 40 : 24), 4));
    char name[33];
    if (!memory_.read_cstring(get_le(wire + (v1 ? 16 : 8), 8), name, sizeof(name)) || !name[0]) return save_error(save_parameter);
    for (const char* c = name; *c; ++c)
        if (!std::isalnum(static_cast<unsigned char>(*c)) && *c != '-' && *c != '_') return save_error(save_parameter);
    std::lock_guard<std::mutex> guard(lock_);
    auto& save = *std::find_if(mounts_.begin(), mounts_.end(), [](const Mount& m) { return !std::strcmp(m.prefix, "/savedata0"); });
    if (save_root_.empty()) return save_error(save_not_found);
    if (save.root >= 0) return save_error(save_busy);
    const std::string path = save_root_ + "/" + name;
    bool created = false;
    struct stat info{};
    if (::stat(path.c_str(), &info) != 0) {
        if (!(mode & (create | create2))) return save_error(save_not_found);
        if (::mkdir(path.c_str(), 0755) != 0) return kernel_error(host_error(errno));
        created = true;
    } else if ((mode & create) && !(mode & create2)) return save_error(save_exists);
    const int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return kernel_error(host_error(errno));
    uint8_t out[64]{};
    std::memcpy(out, "/savedata0", 10);
    put_le(out, 28, created ? 1 : 0, 4);
    if (!memory_.write(result, out, sizeof(out))) { ::close(fd); return save_error(save_parameter); }
    save.root = fd;
    save.writable = (mode & (read_write | create | create2)) != 0 || !(mode & read_only);
    save_dir_ = path;
    return 0;
}
int64_t PS4Libkernel::save_umount(uint64_t mount_point) {
    // 0 (sceSaveDataTerminate): whatever is mounted.
    char point[16] = "/savedata0";
    if (mount_point && !memory_.read_cstring(mount_point, point, sizeof(point))) return save_error(save_parameter);
    std::lock_guard<std::mutex> guard(lock_);
    auto& save = *std::find_if(mounts_.begin(), mounts_.end(), [](const Mount& m) { return !std::strcmp(m.prefix, "/savedata0"); });
    if (std::strcmp(point, "/savedata0") || save.root < 0) return save_error(save_not_mounted);
    ::close(save.root); save.root = -1;
    save_dir_.clear();
    return 0;
}
namespace {
// OrbisSaveDataParam: title[128], subTitle[128], detail[1024], u32 userParam,
// 4 reserved, time_t mtime, 32 reserved. Kept as these bytes in the save's
// sce_sys/maxps4-param.bin.
constexpr size_t save_param_size = 1328;
bool read_host(const std::string& path, std::vector<uint8_t>& bytes) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    bytes.assign(std::istreambuf_iterator<char>(in), {});
    return true;
}
bool write_host(const std::string& path, const uint8_t* data, size_t size) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    return out && out.write(reinterpret_cast<const char*>(data), std::streamsize(size)).good();
}
// A DirNameSearch pattern: '%' matches any run of characters.
bool save_matches(const char* pattern, const char* name) {
    if (!*pattern) return !*name;
    if (*pattern == '%') return save_matches(pattern + 1, name) || (*name && save_matches(pattern, name + 1));
    return *name == *pattern && save_matches(pattern + 1, name + 1);
}
}
int64_t PS4Libkernel::save_service(PS4KernelService service, const PS4KernelCall& c) {
    using S = PS4KernelService;
    auto put = [&](uint64_t address, uint64_t value, size_t width) {
        uint8_t wire[8]; put_le(wire, 0, value, width); return address && memory_.write(address, wire, width);
    };
    auto mounted = [&](uint64_t point) {
        char text[16]{};
        return point && memory_.read_cstring(point, text, sizeof(text)) && !std::strcmp(text, "/savedata0") && !save_dir_.empty();
    };
    auto load_param = [&](std::vector<uint8_t>& param) {
        param.assign(save_param_size, 0);
        std::vector<uint8_t> stored;
        if (read_host(save_dir_ + "/sce_sys/maxps4-param.bin", stored) && stored.size() == save_param_size) param = stored;
    };
    switch (service) {
    case S::save_mount1: return save_mount(c.rdi, c.rsi, true);
    case S::save_umount2: return save_umount(c.rsi); // Umount2(mode, mountPoint*).
    case S::save_event: return save_error(save_not_found); // No event pending.
    // Check/RestoreBackupData: saves are never backed up here, so there is none to find.
    case S::save_no_backup: {
        uint8_t wire[24];
        if (!c.rdi || !memory_.read(c.rdi, wire, sizeof(wire)) || !get_le(wire + 16, 8)) return save_error(save_parameter);
        return save_error(save_not_found);
    }
    case S::save_progress: return c.rdi && put(c.rdi, 0x3f800000, 4) ? 0 : save_error(save_parameter); // 1.0f.
    // GetMountInfo(mountPoint*, {u64 blocks, u64 freeBlocks}*): 32 KiB blocks, plenty free.
    case S::save_mount_info: {
        std::lock_guard<std::mutex> guard(lock_);
        if (!mounted(c.rdi)) return save_error(save_not_mounted);
        return put(c.rsi, 0x8000, 8) && put(c.rsi + 8, 0x8000, 8) ? 0 : save_error(save_parameter);
    }
    // SetParam(mountPoint*, type, buffer, size): 0 all, 1 title, 2 subtitle,
    // 3 detail, 4 user parameter; the mtime is the time of the change.
    case S::save_set_param: case S::save_get_param: {
        std::lock_guard<std::mutex> guard(lock_);
        if (!mounted(c.rdi)) return save_error(save_not_mounted);
        static const size_t offsets[] = {0, 0, 128, 256, 1280}, sizes[] = {save_param_size, 128, 128, 1024, 4};
        if (c.rsi > 4 || !c.rdx) return save_error(save_parameter);
        const size_t offset = offsets[c.rsi], size = sizes[c.rsi];
        std::vector<uint8_t> param;
        load_param(param);
        if (service == S::save_get_param) {
            const size_t count = std::min<size_t>(size, size_t(c.rcx));
            if (!memory_.write(c.rdx, param.data() + offset, count)) return save_error(save_parameter);
            return !c.r8 || put(c.r8, count, 4) ? 0 : save_error(save_parameter);
        }
        if (c.rcx < size || !memory_.read(c.rdx, param.data() + offset, size)) return save_error(save_parameter);
        put_le(param.data(), 1288, uint64_t(::time(nullptr)), 8);
        ::mkdir((save_dir_ + "/sce_sys").c_str(), 0755);
        return write_host(save_dir_ + "/sce_sys/maxps4-param.bin", param.data(), param.size()) ? 0 : kernel_error(io);
    }
    // Save/LoadIcon(mountPoint*, {void* buffer, size_t bufferSize, size_t dataSize}*): sce_sys/icon0.png.
    case S::save_save_icon: case S::save_load_icon: {
        std::lock_guard<std::mutex> guard(lock_);
        if (!mounted(c.rdi)) return save_error(save_not_mounted);
        uint8_t icon[24];
        if (!c.rsi || !memory_.read(c.rsi, icon, sizeof(icon))) return save_error(save_parameter);
        const uint64_t buffer = get_le(icon, 8), capacity = get_le(icon + 8, 8), data = get_le(icon + 16, 8);
        const std::string path = save_dir_ + "/sce_sys/icon0.png";
        if (service == S::save_save_icon) {
            if (!buffer || !data || data > capacity || data > 4 * 1024 * 1024) return save_error(save_parameter);
            std::vector<uint8_t> bytes(static_cast<size_t>(data));
            if (!memory_.read(buffer, bytes.data(), bytes.size())) return save_error(save_parameter);
            ::mkdir((save_dir_ + "/sce_sys").c_str(), 0755);
            return write_host(path, bytes.data(), bytes.size()) ? 0 : kernel_error(io);
        }
        std::vector<uint8_t> bytes;
        if (!read_host(path, bytes)) return save_error(save_not_found);
        if (!buffer || bytes.size() > capacity) return save_error(save_parameter);
        if (!memory_.write(buffer, bytes.data(), bytes.size())) return save_error(save_parameter);
        return put(c.rsi + 16, bytes.size(), 8) ? 0 : save_error(save_parameter);
    }
    // DirNameSearch(cond {userId, titleId*, dirName* pattern@16, key@24, order@28},
    // result {u32 hitNum@0, dirNames*@8, u32 dirNamesNum@16, u32 setNum@20,
    // params*@24, infos*@32}): the save directories, by name.
    case S::save_search: {
        uint8_t cond[32], result[40];
        if (!c.rdi || !c.rsi || !memory_.read(c.rdi, cond, sizeof(cond)) || !memory_.read(c.rsi, result, sizeof(result)))
            return save_error(save_parameter);
        char pattern[33] = "%";
        if (get_le(cond + 16, 8) && !memory_.read_cstring(get_le(cond + 16, 8), pattern, sizeof(pattern))) return save_error(save_parameter);
        std::lock_guard<std::mutex> guard(lock_);
        std::vector<std::string> names;
        if (!save_root_.empty()) if (DIR* dir = ::opendir(save_root_.c_str())) {
            while (const dirent* entry = ::readdir(dir)) {
                const std::string name = entry->d_name;
                if (name.empty() || name[0] == '.' || name.size() > 31 || !save_matches(pattern, name.c_str())) continue;
                struct stat info{};
                if (::stat((save_root_ + "/" + name).c_str(), &info) == 0 && S_ISDIR(info.st_mode)) names.push_back(name);
            }
            ::closedir(dir);
        }
        std::sort(names.begin(), names.end());
        if (get_le(cond + 28, 4) == 1) std::reverse(names.begin(), names.end()); // Descending.
        const uint64_t dir_names = get_le(result + 8, 8), params = get_le(result + 24, 8), infos = get_le(result + 32, 8);
        const uint32_t capacity = uint32_t(get_le(result + 16, 4));
        uint32_t set = 0;
        for (; set < names.size() && set < capacity && dir_names; ++set) {
            uint8_t name[32]{};
            std::memcpy(name, names[set].data(), names[set].size());
            if (!memory_.write(dir_names + 32ULL * set, name, sizeof(name))) return save_error(save_parameter);
            if (params) {
                std::vector<uint8_t> param(save_param_size, 0), stored;
                if (read_host(save_root_ + "/" + names[set] + "/sce_sys/maxps4-param.bin", stored) && stored.size() == save_param_size) param = stored;
                if (!memory_.write(params + uint64_t(save_param_size) * set, param.data(), param.size())) return save_error(save_parameter);
            }
            if (infos) {
                uint8_t info[48]{};
                put_le(info, 0, 0x8000, 8); put_le(info, 8, 0x8000, 8);
                if (!memory_.write(infos + 48ULL * set, info, sizeof(info))) return save_error(save_parameter);
            }
        }
        return put(c.rsi, names.size(), 4) && put(c.rsi + 20, set, 4) ? 0 : save_error(save_parameter);
    }
    // Delete({userId, titleId*, dirName*@16}*): the directory and what it holds.
    case S::save_delete: {
        uint8_t request[24];
        char name[33];
        if (!c.rdi || !memory_.read(c.rdi, request, sizeof(request)) ||
            !memory_.read_cstring(get_le(request + 16, 8), name, sizeof(name)) || !name[0]) return save_error(save_parameter);
        for (const char* ch = name; *ch; ++ch)
            if (!std::isalnum(static_cast<unsigned char>(*ch)) && *ch != '-' && *ch != '_') return save_error(save_parameter);
        std::lock_guard<std::mutex> guard(lock_);
        if (save_root_.empty()) return save_error(save_not_found);
        const std::string path = save_root_ + "/" + name;
        if (path == save_dir_) return save_error(save_busy);
        std::error_code error;
        if (!std::filesystem::is_directory(path, error)) return save_error(save_not_found);
        std::filesystem::remove_all(path, error);
        return error ? kernel_error(io) : 0;
    }
    // Save data memory (v2), on the v1 file (slot 0; parameters and icons
    // ignored). CoD keeps its options there. Setup2(const Setup2*, Result*):
    // memorySize at +8, existedMemorySize at Result+0. Get2(Get2*) and
    // Set2(const Set2*): MemoryData* at +8 ({buf, bufSize, offset}, 64 bytes
    // each), Set2's dataNum at +32.
    case S::save_memory_setup2: case S::save_memory_get2: case S::save_memory_set2: {
        if (!c.rdi) return save_error(save_parameter);
        PS4KernelCall v1 = c;
        if (service == S::save_memory_setup2) {
            uint64_t size = 0;
            if (!memory_.read(c.rdi + 8, &size, 8)) return save_error(save_parameter);
            v1.rsi = size; v1.rdx = c.rsi;
            return save_service(S::save_memory_setup, v1);
        }
        uint64_t data = 0;
        uint32_t count = 1;
        if (!memory_.read(c.rdi + 8, &data, 8)) return save_error(save_parameter);
        if (service == S::save_memory_set2 && !memory_.read(c.rdi + 32, &count, 4)) return save_error(save_parameter);
        if (!data) return 0; // only parameters or an icon
        for (uint32_t n = 0; n < count && n < 64; ++n) {
            uint64_t entry[3] = {};
            if (!memory_.read(data + uint64_t(n) * 64, entry, sizeof entry)) return save_error(save_parameter);
            v1.rsi = entry[0]; v1.rdx = entry[1]; v1.rcx = entry[2];
            const int64_t done = save_service(service == S::save_memory_get2 ? S::save_memory_get : S::save_memory_set, v1);
            if (done) return done;
        }
        return 0;
    }
    // Save data memory (v1): SetupSaveDataMemory(userId, size, size_t* existed),
    // Get/SetSaveDataMemory(userId, buffer, size, offset): one file per game.
    case S::save_memory_setup: case S::save_memory_get: case S::save_memory_set: {
        std::lock_guard<std::mutex> guard(lock_);
        if (save_root_.empty()) return save_error(save_not_found);
        const std::string path = save_root_ + "/sdmemory.bin";
        if (service == S::save_memory_setup) {
            if (!c.rsi || c.rsi > 16 * 1024 * 1024) return save_error(save_parameter);
            struct stat info{};
            const uint64_t existed = ::stat(path.c_str(), &info) == 0 ? uint64_t(info.st_size) : 0;
            if (c.rdx && !put(c.rdx, existed, 8)) return save_error(save_parameter);
            if (existed < c.rsi) {
                const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
                if (fd < 0) return kernel_error(host_error(errno));
                const int resized = ::ftruncate(fd, off_t(c.rsi));
                ::close(fd);
                if (resized) return kernel_error(io);
            }
            return 0;
        }
        if (!c.rsi || !c.rdx || c.rdx > 16 * 1024 * 1024 || c.rcx > 16 * 1024 * 1024) return save_error(save_parameter);
        std::vector<uint8_t> bytes(static_cast<size_t>(c.rdx));
        const int fd = ::open(path.c_str(), (service == S::save_memory_set ? O_RDWR : O_RDONLY) | O_CLOEXEC);
        if (fd < 0) return save_error(save_not_found);
        ssize_t done;
        if (service == S::save_memory_get) {
            done = ::pread(fd, bytes.data(), bytes.size(), off_t(c.rcx));
            ::close(fd);
            if (done < 0) return kernel_error(io);
            // A short read past the end leaves the rest zeroed.
            return memory_.write(c.rsi, bytes.data(), bytes.size()) ? 0 : save_error(save_parameter);
        }
        if (!memory_.read(c.rsi, bytes.data(), bytes.size())) { ::close(fd); return save_error(save_parameter); }
        done = ::pwrite(fd, bytes.data(), bytes.size(), off_t(c.rcx));
        ::close(fd);
        return done == ssize_t(bytes.size()) ? 0 : kernel_error(io);
    }
    default: return kernel_error(nosys);
    }
}
// sceAppContentTemporaryDataMount2(option, OrbisAppContentMountPoint*):
// /temp0 on a fresh directory under the host's temporary directory, opened
// without closing the game's files; the mount point string is written back.
int64_t PS4Libkernel::temp_mount(uint64_t mount_point) {
    if (!mount_point) return signed32(0x80D90002U);
    const char* tmp = std::getenv("TMPDIR");
    const std::string path = std::string(tmp && *tmp ? tmp : "/tmp") + "/maxps4-temp0";
    if (::mkdir(path.c_str(), 0755) != 0 && errno != EEXIST) return kernel_error(host_error(errno));
    const int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return kernel_error(host_error(errno));
    uint8_t point[16]{};
    std::memcpy(point, "/temp0", 6);
    if (!memory_.write(mount_point, point, sizeof(point))) { ::close(fd); return signed32(0x80D90002U); }
    std::lock_guard<std::mutex> guard(lock_);
    auto& temp = *std::find_if(mounts_.begin(), mounts_.end(), [](const Mount& m) { return !std::strcmp(m.prefix, "/temp0"); });
    if (temp.root >= 0) ::close(temp.root);
    temp.root = fd;
    return 0;
}
namespace {
// SHA-1 (FIPS 180-4), for the NID of a symbol name sceKernelDlsym is given.
std::array<uint8_t, 20> sha1(const uint8_t* data, size_t size) {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    std::vector<uint8_t> m(data, data + size);
    const uint64_t bits = uint64_t(size) * 8;
    m.push_back(0x80);
    while (m.size() % 64 != 56) m.push_back(0);
    for (int i = 7; i >= 0; --i) m.push_back(uint8_t(bits >> (i * 8)));
    auto rotl = [](uint32_t x, int n) { return (x << n) | (x >> (32 - n)); };
    for (size_t chunk = 0; chunk < m.size(); chunk += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i)
            w[i] = uint32_t(m[chunk + 4 * i]) << 24 | uint32_t(m[chunk + 4 * i + 1]) << 16 |
                   uint32_t(m[chunk + 4 * i + 2]) << 8 | uint32_t(m[chunk + 4 * i + 3]);
        for (int i = 16; i < 80; ++i) w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            const uint32_t f = i < 20 ? (b & c) | (~b & d) : i < 40 ? b ^ c ^ d : i < 60 ? (b & c) | (b & d) | (c & d) : b ^ c ^ d;
            const uint32_t k = i < 20 ? 0x5A827999 : i < 40 ? 0x6ED9EBA1 : i < 60 ? 0x8F1BBCDC : 0xCA62C1D6;
            const uint32_t t = rotl(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rotl(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    std::array<uint8_t, 20> out{};
    for (int i = 0; i < 5; ++i) for (int j = 0; j < 4; ++j) out[size_t(4 * i + j)] = uint8_t(h[i] >> (24 - 8 * j));
    return out;
}
}
// A symbol's NID: the first 8 bytes of SHA-1(name + fixed suffix), reversed,
// in base64 with '-' for '/' and no padding (11 characters).
std::string ps4_nid(const std::string& name) {
    static const uint8_t suffix[16] = {0x51,0x8D,0x64,0xA6,0x35,0xDE,0xD8,0xC1,0xE6,0xB0,0x39,0xB1,0xC3,0xE5,0x52,0x30};
    std::vector<uint8_t> input(name.begin(), name.end());
    input.insert(input.end(), std::begin(suffix), std::end(suffix));
    const auto digest = sha1(input.data(), input.size());
    uint8_t bytes[8];
    for (int i = 0; i < 8; ++i) bytes[i] = digest[size_t(7 - i)];
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    std::string out;
    uint32_t buffer = 0; int held = 0;
    for (uint8_t byte : bytes) {
        buffer = buffer << 8 | byte; held += 8;
        while (held >= 6) { held -= 6; out += alphabet[(buffer >> held) & 63]; }
    }
    if (held) out += alphabet[(buffer << (6 - held)) & 63];
    return out;
}
int64_t PS4Libkernel::module_service(PS4KernelService service, const PS4KernelCall& c) {
    using S = PS4KernelService;
    std::lock_guard<std::mutex> guard(lock_);
    auto put = [&](uint64_t address, uint64_t value, size_t width) {
        uint8_t wire[8]; put_le(wire, 0, value, width); return address && memory_.write(address, wire, width);
    };
    switch (service) {
    // LoadStartModule(path, args, argp, flags, opt, int* result): the loaded
    // module of that file name (any directory), started at boot.
    case S::module_load_start: {
        char path[PS4KernelPath::max_path];
        if (!memory_.read_cstring(c.rdi, path, sizeof(path))) return kernel_error(fault);
        const char* slash = std::strrchr(path, '/');
        const std::string file = slash ? slash + 1 : path;
        for (size_t i = 0; i < modules_.size(); ++i) {
            const auto& name = modules_[i].name;
            const char* tail = std::strrchr(name.c_str(), '/');
            if (::strcasecmp(tail ? tail + 1 : name.c_str(), file.c_str()) != 0) continue;
            if (c.r9 && !put(c.r9, 0, 4)) return kernel_error(fault);
            return int64_t(i + 1);
        }
        return kernel_error(noent);
    }
    // Dlsym(handle, const char* symbol, void** address).
    case S::module_dlsym: {
        if (!c.rdi || c.rdi > modules_.size()) return kernel_error(srch);
        char symbol[256];
        if (!memory_.read_cstring(c.rsi, symbol, sizeof(symbol)) || !c.rdx) return kernel_error(fault);
        const auto& exports = modules_[size_t(c.rdi - 1)].exports;
        const auto found = exports.find(ps4_nid(symbol));
        if (found == exports.end()) return kernel_error(srch);
        return put(c.rdx, found->second, 8) ? 0 : kernel_error(fault);
    }
    // GetModuleList(int* handles, size_t capacity, size_t* count).
    case S::module_list: {
        const size_t n = std::min<size_t>(modules_.size(), c.rsi);
        for (size_t i = 0; i < n; ++i) if (!put(c.rdi + 4 * i, i + 1, 4)) return kernel_error(fault);
        return put(c.rdx, modules_.size(), 8) ? 0 : kernel_error(fault);
    }
    // GetModuleInfoFromAddr(address, flags, OrbisKernelModuleInfoEx*) and
    // GetModuleInfoInternal(handle, Ex*): 0x1a8 bytes; GetModuleInfo(handle,
    // OrbisKernelModuleInfo*): 0x160 bytes. Name, handle, eh_frame, segments.
    case S::module_info: case S::module_info_ex: {
        const bool by_address = service == S::module_info_ex && c.rdi > modules_.size();
        size_t index = SIZE_MAX;
        if (by_address) { for (size_t i = 0; i < modules_.size(); ++i) if (c.rdi >= modules_[i].base && c.rdi < modules_[i].end) index = i; }
        else if (c.rdi && c.rdi <= modules_.size()) index = size_t(c.rdi - 1);
        const uint64_t out = by_address ? c.rdx : c.rsi;
        if (index == SIZE_MAX || !out) return kernel_error(srch);
        const LoadedModule& m = modules_[index];
        uint64_t eh_frame = 0, eh_size = 0;
        eh_frame_of(m, eh_frame, eh_size);
        const char* tail = std::strrchr(m.name.c_str(), '/');
        const char* name = tail ? tail + 1 : m.name.c_str();
        const size_t segments = std::min<size_t>(m.segments.size(), 4);
        if (service == S::module_info) {
            uint8_t info[0x160]{};
            put_le(info, 0, sizeof(info), 8);
            std::memcpy(info + 8, name, std::min<size_t>(std::strlen(name), 255));
            for (size_t s = 0; s < segments; ++s) {
                put_le(info, 264 + 16 * s, m.segments[s].address, 8);
                put_le(info, 272 + 16 * s, m.segments[s].size, 4);
                put_le(info, 276 + 16 * s, m.segments[s].protection, 4);
            }
            put_le(info, 328, segments, 4);
            return memory_.write(out, info, sizeof(info)) ? 0 : kernel_error(fault);
        }
        uint8_t info[0x1a8]{};
        put_le(info, 0, sizeof(info), 8);
        std::memcpy(info + 8, name, std::min<size_t>(std::strlen(name), 255));
        put_le(info, 264, index + 1, 4);
        put_le(info, 328, m.eh_frame_hdr, 8); put_le(info, 336, eh_frame, 8);
        put_le(info, 344, m.eh_frame_hdr_size, 4); put_le(info, 348, eh_size, 4);
        for (size_t s = 0; s < segments; ++s) {
            put_le(info, 352 + 16 * s, m.segments[s].address, 8);
            put_le(info, 360 + 16 * s, m.segments[s].size, 4);
            put_le(info, 364 + 16 * s, m.segments[s].protection, 4);
        }
        put_le(info, 416, segments, 4); put_le(info, 420, 1, 4); // One reference.
        return memory_.write(out, info, sizeof(info)) ? 0 : kernel_error(fault);
    }
    // GetModuleInfoForUnwind(address, flags, info*): u64 size (0x130), name
    // char[256], eh_frame_hdr, eh_frame, eh_frame size, first segment and size.
    case S::module_info_unwind: {
        const LoadedModule* found = nullptr;
        for (const auto& m : modules_) if (c.rdi >= m.base && c.rdi < m.end) found = &m;
        if (!found || !c.rdx) return kernel_error(srch);
        uint64_t eh_frame = 0, eh_size = 0;
        eh_frame_of(*found, eh_frame, eh_size);
        uint8_t info[0x130]{};
        put_le(info, 0, sizeof(info), 8);
        const char* tail = std::strrchr(found->name.c_str(), '/');
        const char* name = tail ? tail + 1 : found->name.c_str();
        std::memcpy(info + 8, name, std::min<size_t>(std::strlen(name), 255));
        put_le(info, 264, found->eh_frame_hdr, 8);
        put_le(info, 272, eh_frame, 8);
        put_le(info, 280, eh_size, 8);
        put_le(info, 288, found->base, 8);
        put_le(info, 296, found->end - found->base, 8);
        return memory_.write(c.rdx, info, sizeof(info)) ? 0 : kernel_error(fault);
    }
    default: return kernel_error(nosys);
    }
}
// A module's eh_frame, from its PT_GNU_EH_FRAME header, and its size.
void PS4Libkernel::eh_frame_of(const LoadedModule& module, uint64_t& eh_frame, uint64_t& eh_size) const {
    const LoadedModule* found = &module;
    eh_frame = eh_size = 0;
    {
        uint8_t hdr[12]{};
        if (found->eh_frame_hdr && memory_.read(found->eh_frame_hdr, hdr, sizeof(hdr)) && hdr[0] == 1) {
            // eh_frame_ptr, encoded by hdr[1]: (pc-relative 0x10 |) udata4 3,
            // sdata4 0x0b, udata8 4 or sdata8 0x0c.
            const uint8_t encoding = hdr[1];
            const uint64_t field = found->eh_frame_hdr + 4;
            int64_t value = 0;
            switch (encoding & 0x0f) {
            case 0x03: value = int64_t(get_le(hdr + 4, 4)); break;
            case 0x0b: value = int64_t(int32_t(get_le(hdr + 4, 4))); break;
            case 0x04: case 0x0c: value = int64_t(get_le(hdr + 4, 8)); break;
            default: break;
            }
            if ((encoding & 0x70) == 0x10) eh_frame = uint64_t(int64_t(field) + value);
            else if ((encoding & 0x70) == 0) eh_frame = uint64_t(value);
            // Its size: CIE/FDE records up to the zero terminator, in the module.
            for (uint64_t at = eh_frame; eh_frame && at + 4 <= found->end;) {
                uint8_t word[12];
                if (!memory_.read(at, word, 4)) break;
                uint64_t length = get_le(word, 4), header = 4;
                if (length == 0) { eh_size = at + 4 - eh_frame; break; }
                if (length == 0xffffffffULL) {
                    if (!memory_.read(at + 4, word + 4, 8)) break;
                    length = get_le(word + 4, 8); header = 12;
                }
                if (length > found->end - at) break;
                at += header + length;
            }
        }
    }
}
int64_t PS4Libkernel::add_addcont(const char* label, const char* directory) {
    if (!label || std::strlen(label) != 16 || !directory || !*directory) return kernel_error(inval);
    std::lock_guard<std::mutex> guard(lock_);
    addcont_.push_back({label, directory});
    return 0;
}
const PS4Libkernel::Addcont* PS4Libkernel::find_addcont(uint64_t label) const {
    char text[17]{};
    if (!label || !memory_.read(label, text, 16)) return nullptr;
    for (const auto& add : addcont_) if (add.label == text) return &add;
    return nullptr;
}
// OrbisAppContentAddcontInfo: entitlement label char[17] + 3 padding, u32
// status (4: installed). GetAddcontInfoList(serviceLabel, list, listNum, hitNum*).
int64_t PS4Libkernel::addcont_list(uint64_t list, uint32_t count, uint64_t hit) {
    constexpr int64_t parameter = int32_t(0x80D90002U);
    std::lock_guard<std::mutex> guard(lock_);
    if (!hit) return parameter;
    uint32_t written = 0;
    if (list) for (const auto& add : addcont_) {
        if (written == count) break;
        uint8_t entry[24]{};
        std::memcpy(entry, add.label.data(), 16);
        put_le(entry, 20, 4, 4);
        if (!memory_.write(list + uint64_t(written) * 24, entry, sizeof(entry))) return parameter;
        ++written;
    }
    uint8_t total[4]; put_le(total, 0, list ? written : uint32_t(addcont_.size()), 4);
    return memory_.write(hit, total, 4) ? 0 : parameter;
}
int64_t PS4Libkernel::addcont_info(uint64_t label, uint64_t info) {
    std::lock_guard<std::mutex> guard(lock_);
    const Addcont* add = find_addcont(label);
    if (!add) return int32_t(0x80D90005U); // Not found.
    uint8_t entry[24]{};
    std::memcpy(entry, add->label.data(), 16);
    put_le(entry, 20, 4, 4);
    return info && memory_.write(info, entry, sizeof(entry)) ? 0 : int32_t(0x80D90002U);
}
// AddcontMount(serviceLabel, label*, mountPoint*): the add-on's directory at
// /addcont0 (a later mount replaces it), opened without closing other files.
int64_t PS4Libkernel::addcont_mount(uint64_t label, uint64_t mount_point) {
    std::string path;
    {
        std::lock_guard<std::mutex> guard(lock_);
        const Addcont* add = find_addcont(label);
        if (!add) return int32_t(0x80D90005U);
        path = add->path;
    }
    if (!mount_point) return int32_t(0x80D90002U);
    const int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return kernel_error(host_error(errno));
    uint8_t point[16]{};
    std::memcpy(point, "/addcont0", 9);
    if (!memory_.write(mount_point, point, sizeof(point))) { ::close(fd); return int32_t(0x80D90002U); }
    std::lock_guard<std::mutex> guard(lock_);
    auto& mount = *std::find_if(mounts_.begin(), mounts_.end(), [](const Mount& m) { return !std::strcmp(m.prefix, "/addcont0"); });
    if (mount.root >= 0) ::close(mount.root);
    mount.root = fd;
    return 0;
}
int64_t PS4Libkernel::addcont_unmount(uint64_t mount_point) {
    char point[16]{};
    if (!mount_point || !memory_.read_cstring(mount_point, point, sizeof(point))) return int32_t(0x80D90002U);
    std::lock_guard<std::mutex> guard(lock_);
    auto& mount = *std::find_if(mounts_.begin(), mounts_.end(), [](const Mount& m) { return !std::strcmp(m.prefix, "/addcont0"); });
    if (std::strcmp(point, "/addcont0") || mount.root < 0) return int32_t(0x80D90002U);
    ::close(mount.root); mount.root = -1;
    return 0;
}
namespace {
// Days from 1970-01-01 to a civil date and back (H. Hinnant's algorithms).
int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = unsigned(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + int64_t(doe) - 719468;
}
void civil_from_days(int64_t z, int64_t& y, unsigned& m, unsigned& d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = unsigned(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3 : -9);
    y = int64_t(yoe) + era * 400 + (m <= 2);
}
constexpr uint64_t unix_epoch_tick = 62135596800ULL * 1000000ULL; // 0001-01-01 to 1970-01-01.
bool leap(int64_t y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
unsigned days_in_month(int64_t y, unsigned m) {
    static constexpr unsigned length[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return m == 2 && leap(y) ? 29 : length[m - 1];
}
int64_t local_offset_us() {
    const time_t now = ::time(nullptr);
    tm local{};
    return ::localtime_r(&now, &local) ? int64_t(local.tm_gmtoff) * 1000000 : 0;
}
}
// OrbisRtcDateTime: u16 year, month, day, hour, minute, second; u32 microsecond.
int64_t PS4Libkernel::rtc(PS4KernelService service, const PS4KernelCall& c) {
    using S = PS4KernelService;
    constexpr int64_t invalid = int32_t(0x80B50002U), bad_pointer = int32_t(0x80B50001U);
    constexpr int64_t invalid_year = int32_t(0x80B50008U); // then month, day, hour, minute, second, microsecond
    auto now_tick = [] {
        timespec t{};
        ::clock_gettime(CLOCK_REALTIME, &t);
        return unix_epoch_tick + uint64_t(t.tv_sec) * 1000000 + uint64_t(t.tv_nsec) / 1000;
    };
    auto put_tick = [&](uint64_t address, uint64_t tick) {
        uint8_t wire[8]; put_le(wire, 0, tick, 8); return address && memory_.write(address, wire, 8);
    };
    auto get_tick = [&](uint64_t address, uint64_t& tick) {
        uint8_t wire[8]; if (!address || !memory_.read(address, wire, 8)) return false;
        tick = get_le(wire, 8); return true;
    };
    auto put_date = [&](uint64_t address, uint64_t tick) {
        if (!address) return false;
        const int64_t micros = int64_t(tick) - int64_t(unix_epoch_tick);
        int64_t days = micros / 86400000000LL, rest = micros % 86400000000LL;
        if (rest < 0) { rest += 86400000000LL; --days; }
        int64_t y; unsigned m, d;
        civil_from_days(days, y, m, d);
        uint8_t wire[16]{};
        const uint64_t seconds = uint64_t(rest) / 1000000;
        put_le(wire, 0, uint64_t(y), 2); put_le(wire, 2, m, 2); put_le(wire, 4, d, 2);
        put_le(wire, 6, seconds / 3600, 2); put_le(wire, 8, seconds / 60 % 60, 2); put_le(wire, 10, seconds % 60, 2);
        put_le(wire, 12, uint64_t(rest) % 1000000, 4);
        return memory_.write(address, wire, sizeof(wire));
    };
    switch (service) {
    case S::rtc_current_tick: return put_tick(c.rdi, now_tick()) ? 0 : bad_pointer;
    // GetCurrentClock(dateTime*, timeZone minutes).
    case S::rtc_current_clock:
        return put_date(c.rdi, now_tick() + uint64_t(int64_t(signed32(c.rsi)) * 60000000)) ? 0 : bad_pointer;
    case S::rtc_current_local: return put_date(c.rdi, now_tick() + uint64_t(local_offset_us())) ? 0 : bad_pointer;
    // GetTick(const dateTime*, tick*).
    case S::rtc_get_tick: {
        uint8_t wire[16];
        if (!c.rdi || !c.rsi || !memory_.read(c.rdi, wire, sizeof(wire))) return bad_pointer;
        const unsigned year = unsigned(get_le(wire, 2)), month = unsigned(get_le(wire + 2, 2)), day = unsigned(get_le(wire + 4, 2));
        const uint64_t hour = get_le(wire + 6, 2), minute = get_le(wire + 8, 2), second = get_le(wire + 10, 2), micro = get_le(wire + 12, 4);
        if (!year || year > 9999 || !month || month > 12 || !day || day > 31 || hour > 23 || minute > 59 || second > 59 || micro > 999999)
            return invalid;
        const int64_t days = days_from_civil(year, month, day);
        const uint64_t tick = uint64_t(int64_t(unix_epoch_tick) + days * 86400000000LL) + ((hour * 60 + minute) * 60 + second) * 1000000 + micro;
        return put_tick(c.rsi, tick) ? 0 : bad_pointer;
    }
    // GetTime_t(const dateTime*, time_t*): seconds since 1970 (UTC).
    case S::rtc_time_t: {
        uint8_t wire[16];
        if (!c.rdi || !c.rsi || !memory_.read(c.rdi, wire, sizeof(wire))) return bad_pointer;
        const unsigned year = unsigned(get_le(wire, 2)), month = unsigned(get_le(wire + 2, 2)), day = unsigned(get_le(wire + 4, 2));
        const int64_t hour = int64_t(get_le(wire + 6, 2)), minute = int64_t(get_le(wire + 8, 2)), second = int64_t(get_le(wire + 10, 2));
        if (!year || year > 9999 || !month || month > 12 || !day || day > 31 || hour > 23 || minute > 59 || second > 59)
            return invalid;
        const int64_t seconds = days_from_civil(year, month, day) * 86400 + (hour * 60 + minute) * 60 + second;
        uint8_t out[8]; put_le(out, 0, uint64_t(seconds), 8);
        return memory_.write(c.rsi, out, 8) ? 0 : bad_pointer;
    }
    // SetTick(dateTime*, const tick*).
    case S::rtc_set_tick: {
        uint64_t tick = 0;
        if (!get_tick(c.rsi, tick)) return bad_pointer;
        return put_date(c.rdi, tick) ? 0 : bad_pointer;
    }
    case S::rtc_resolution: return 1000000;
    // ConvertUtcToLocalTime(const utc tick*, local tick*).
    case S::rtc_utc_to_local: {
        uint64_t tick = 0;
        if (!get_tick(c.rdi, tick)) return bad_pointer;
        return put_tick(c.rsi, tick + uint64_t(local_offset_us())) ? 0 : bad_pointer;
    }
    case S::rtc_local_to_utc: {
        uint64_t tick = 0;
        if (!get_tick(c.rdi, tick)) return bad_pointer;
        return put_tick(c.rsi, tick - uint64_t(local_offset_us())) ? 0 : bad_pointer;
    }
    // TickAdd*(out tick*, const in tick*, add): Hours to Weeks take an int32, the others an int64.
    case S::rtc_add_micro: case S::rtc_add_seconds: case S::rtc_add_minutes: case S::rtc_add_hours:
    case S::rtc_add_days: case S::rtc_add_weeks: {
        uint64_t tick = 0;
        if (!c.rdi || !get_tick(c.rsi, tick)) return bad_pointer;
        const bool narrow = service == S::rtc_add_hours || service == S::rtc_add_days || service == S::rtc_add_weeks;
        const int64_t add = narrow ? int64_t(int32_t(uint32_t(c.rdx))) : int64_t(c.rdx);
        const int64_t unit = service == S::rtc_add_micro ? 1 : service == S::rtc_add_seconds ? 1000000LL
                           : service == S::rtc_add_minutes ? 60000000LL : service == S::rtc_add_hours ? 3600000000LL
                           : service == S::rtc_add_days ? 86400000000LL : 604800000000LL;
        return put_tick(c.rdi, tick + uint64_t(add * unit)) ? 0 : bad_pointer;
    }
    // TickAddMonths/Years(out, in, int32): the same day and time, the day clamped to the
    // target month's length; a result outside years 1 to 9999 is an invalid year.
    case S::rtc_add_months: case S::rtc_add_years: {
        uint64_t tick = 0;
        if (!c.rdi || !get_tick(c.rsi, tick)) return bad_pointer;
        const int64_t add = int64_t(int32_t(uint32_t(c.rdx)));
        const int64_t micros = int64_t(tick) - int64_t(unix_epoch_tick);
        int64_t days = micros / 86400000000LL, rest = micros % 86400000000LL;
        if (rest < 0) { rest += 86400000000LL; --days; }
        int64_t y; unsigned m, d;
        civil_from_days(days, y, m, d);
        int64_t months = y * 12 + (m - 1) + (service == S::rtc_add_months ? add : add * 12);
        const int64_t year = months / 12;
        const unsigned month = unsigned(months % 12) + 1;
        if (months < 12 || year > 9999) return invalid_year;
        d = std::min(d, days_in_month(year, month));
        return put_tick(c.rdi, uint64_t(int64_t(unix_epoch_tick) + days_from_civil(year, month, d) * 86400000000LL + rest)) ? 0 : bad_pointer;
    }
    // CompareTick(a*, b*): 1 when a <= b, else 0 (as libSceRtc returns it).
    case S::rtc_compare: {
        uint64_t a = 0, b = 0;
        if (!get_tick(c.rdi, a) || !get_tick(c.rsi, b)) return bad_pointer;
        return a <= b ? 1 : 0;
    }
    // CheckValid(const dateTime*): the first field out of range names the error.
    case S::rtc_check_valid: {
        uint8_t wire[16];
        if (!c.rdi || !memory_.read(c.rdi, wire, sizeof(wire))) return bad_pointer;
        const unsigned year = unsigned(get_le(wire, 2)), month = unsigned(get_le(wire + 2, 2)), day = unsigned(get_le(wire + 4, 2));
        if (!year || year > 9999) return invalid_year;
        if (!month || month > 12) return invalid_year + 1;
        if (!day || day > days_in_month(year, month)) return invalid_year + 2;
        if (get_le(wire + 6, 2) > 23) return invalid_year + 3;
        if (get_le(wire + 8, 2) > 59) return invalid_year + 4;
        if (get_le(wire + 10, 2) > 59) return invalid_year + 5;
        if (get_le(wire + 12, 4) > 999999) return invalid_year + 6;
        return 0;
    }
    // GetDayOfWeek(year, month, day): 0 Sunday to 6 Saturday.
    case S::rtc_day_of_week: {
        const int32_t year = int32_t(uint32_t(c.rdi)), month = int32_t(uint32_t(c.rsi)), day = int32_t(uint32_t(c.rdx));
        if (year < 1 || year > 9999) return invalid_year;
        if (month < 1 || month > 12) return invalid_year + 1;
        if (day < 1 || unsigned(day) > days_in_month(year, unsigned(month))) return invalid_year + 2;
        const int64_t weekday = (days_from_civil(year, unsigned(month), unsigned(day)) + 4) % 7; // 1970-01-01 was a Thursday
        return weekday < 0 ? weekday + 7 : weekday;
    }
    case S::rtc_days_in_month: {
        const int32_t year = int32_t(uint32_t(c.rdi)), month = int32_t(uint32_t(c.rsi));
        if (year < 1) return invalid_year;
        if (month < 1 || month > 12) return invalid_year + 1;
        return days_in_month(year, unsigned(month));
    }
    case S::rtc_leap_year: {
        const int32_t year = int32_t(uint32_t(c.rdi));
        if (year < 1) return invalid_year;
        return leap(year) ? 1 : 0;
    }
    // SetTime_t(dateTime*, time_t).
    case S::rtc_set_time_t:
        return put_date(c.rdi, uint64_t(int64_t(unix_epoch_tick) + int64_t(c.rsi) * 1000000)) ? 0 : bad_pointer;
    // GetWin32FileTime(const dateTime*, u64*): 100 ns since 1601-01-01 (UTC);
    // SetWin32FileTime(dateTime*, u64 fileTime).
    case S::rtc_get_filetime: case S::rtc_set_filetime: {
        const int64_t epoch1601 = int64_t(unix_epoch_tick) + days_from_civil(1601, 1, 1) * 86400000000LL;
        if (service == S::rtc_set_filetime) return put_date(c.rdi, uint64_t(epoch1601 + int64_t(c.rsi / 10))) ? 0 : bad_pointer;
        uint8_t wire[16];
        if (!c.rdi || !c.rsi || !memory_.read(c.rdi, wire, sizeof(wire))) return bad_pointer;
        const unsigned year = unsigned(get_le(wire, 2)), month = unsigned(get_le(wire + 2, 2)), day = unsigned(get_le(wire + 4, 2));
        const uint64_t hour = get_le(wire + 6, 2), minute = get_le(wire + 8, 2), second = get_le(wire + 10, 2), micro = get_le(wire + 12, 4);
        if (year < 1601 || year > 9999 || !month || month > 12 || !day || day > days_in_month(year, month) || hour > 23 ||
            minute > 59 || second > 59 || micro > 999999)
            return invalid;
        const int64_t tick = int64_t(unix_epoch_tick) + days_from_civil(year, month, day) * 86400000000LL +
                             int64_t(((hour * 60 + minute) * 60 + second) * 1000000 + micro);
        uint8_t out[8]; put_le(out, 0, uint64_t(tick - epoch1601) * 10, 8);
        return memory_.write(c.rsi, out, 8) ? 0 : bad_pointer;
    }
    // RFC 3339 "2000-01-01T00:00:00.00Z" (two decimals, zone "+hh:mm") and RFC 2822
    // "Sat, 01 Jan 2000 00:00:00 +0000", at the tick plus the zone's minutes.
    case S::rtc_format_3339: case S::rtc_format_3339_local: case S::rtc_format_2822: case S::rtc_format_2822_local: {
        if (!c.rdi) return bad_pointer;
        uint64_t tick = now_tick();
        if (c.rsi && !get_tick(c.rsi, tick)) return bad_pointer;
        const bool local = service == S::rtc_format_3339_local || service == S::rtc_format_2822_local;
        const int64_t zone = local ? local_offset_us() / 60000000 : int64_t(signed32(c.rdx));
        const int64_t micros = int64_t(tick) - int64_t(unix_epoch_tick) + zone * 60000000;
        int64_t days = micros / 86400000000LL, rest = micros % 86400000000LL;
        if (rest < 0) { rest += 86400000000LL; --days; }
        int64_t year; unsigned month, day;
        civil_from_days(days, year, month, day);
        if (year < 1 || year > 9999) return invalid;
        const unsigned seconds = unsigned(rest / 1000000), centis = unsigned(rest % 1000000 / 10000);
        const int64_t magnitude = zone < 0 ? -zone : zone;
        const char sign = zone < 0 ? '-' : '+';
        char text[48];
        if (service == S::rtc_format_3339 || service == S::rtc_format_3339_local) {
            int n = std::snprintf(text, sizeof(text), "%04d-%02u-%02uT%02u:%02u:%02u.%02u", int(year), month, day,
                                  seconds / 3600, seconds / 60 % 60, seconds % 60, centis);
            if (zone) std::snprintf(text + n, sizeof(text) - size_t(n), "%c%02d:%02d", sign, int(magnitude / 60), int(magnitude % 60));
            else std::snprintf(text + n, sizeof(text) - size_t(n), "Z");
        } else {
            static constexpr const char* week[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
            static constexpr const char* months[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
            const int64_t weekday = ((days + 4) % 7 + 7) % 7; // 1970-01-01 was a Thursday
            std::snprintf(text, sizeof(text), "%s, %02u %s %04d %02u:%02u:%02u %c%02d%02d", week[weekday], day, months[month - 1],
                          int(year), seconds / 3600, seconds / 60 % 60, seconds % 60, sign, int(magnitude / 60), int(magnitude % 60));
        }
        return memory_.write(c.rdi, text, std::strlen(text) + 1) ? 0 : bad_pointer;
    }
    // ParseRFC3339(tick*, text): "2024-01-31T07:00:00.12Z" or "...+hh:mm" (any fraction
    // digits, up to microseconds); ParseDateTime also reads RFC 2822 "Wed, 31 Jan 2024
    // 07:00:00 +0000" (day of one or two digits, GMT/UT/Z for +0000). The tick is UTC.
    case S::rtc_parse_3339: case S::rtc_parse_any: {
        constexpr int64_t bad_parse = int32_t(0x80B50007U);
        char text[64]{};
        if (!c.rdi || !c.rsi || !memory_.read_cstring(c.rsi, text, sizeof(text))) return bad_pointer;
        const size_t length = std::strlen(text);
        size_t at = 0;
        // Exactly `digits` digits, or nothing read.
        auto number = [&](size_t digits, unsigned& value) {
            if (length - at < digits) return false;
            unsigned read = 0;
            for (size_t i = 0; i < digits; ++i) {
                const char ch = text[at + i];
                if (ch < '0' || ch > '9') return false;
                read = read * 10 + unsigned(ch - '0');
            }
            at += digits;
            value = read;
            return true;
        };
        auto expect = [&](char ch) { if (at < length && text[at] == ch) { ++at; return true; } return false; };
        unsigned year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0, micro = 0;
        int64_t zone = 0; // minutes east of UTC
        const bool rfc3339 = length > 4 && text[4] == '-';
        if (rfc3339) {
            if (!number(4, year) || !expect('-') || !number(2, month) || !expect('-') || !number(2, day)) return bad_parse;
            if (!(expect('T') || expect('t') || expect(' '))) return bad_parse;
            if (!number(2, hour) || !expect(':') || !number(2, minute) || !expect(':') || !number(2, second)) return bad_parse;
            if (expect('.')) {
                unsigned scale = 100000, digits = 0;
                while (at < length && text[at] >= '0' && text[at] <= '9') {
                    micro += unsigned(text[at++] - '0') * scale;
                    scale /= 10;
                    ++digits;
                }
                if (!digits) return bad_parse;
            }
            if (!(expect('Z') || expect('z'))) {
                const bool east = expect('+');
                if (!east && !expect('-')) return bad_parse;
                unsigned zh = 0, zm = 0;
                if (!number(2, zh) || !expect(':') || !number(2, zm) || zh > 23 || zm > 59) return bad_parse;
                zone = (east ? 1 : -1) * int64_t(zh * 60 + zm);
            }
        } else {
            if (service == S::rtc_parse_3339) return bad_parse;
            static constexpr const char* months[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
            if (length > 4 && text[3] == ',') at = 4; // the day of the week is optional
            while (expect(' ')) {}
            if (!number(2, day) && !number(1, day)) return bad_parse;
            if (!expect(' ') || length - at < 4) return bad_parse;
            for (unsigned m = 0; m < 12; ++m) if (!strncasecmp(text + at, months[m], 3)) month = m + 1;
            at += 3;
            if (!month || !expect(' ') || !number(4, year) || !expect(' ')) return bad_parse;
            if (!number(2, hour) || !expect(':') || !number(2, minute) || !expect(':') || !number(2, second) || !expect(' ')) return bad_parse;
            if (!strcmp(text + at, "GMT") || !strcmp(text + at, "UT") || !strcmp(text + at, "Z")) {
                at = length;
            } else {
                const bool east = expect('+');
                if (!east && !expect('-')) return bad_parse;
                unsigned zh = 0, zm = 0;
                if (!number(2, zh) || !number(2, zm) || zh > 23 || zm > 59) return bad_parse;
                zone = (east ? 1 : -1) * int64_t(zh * 60 + zm);
            }
        }
        if (at != length || !year || year > 9999 || !month || month > 12 || !day || day > days_in_month(year, month) ||
            hour > 23 || minute > 59 || second > 59)
            return bad_parse;
        const int64_t tick = int64_t(unix_epoch_tick) + days_from_civil(year, month, day) * 86400000000LL +
                             (int64_t(hour * 60 + minute) * 60 + second) * 1000000 + micro - zone * 60000000;
        return tick >= 0 && put_tick(c.rdi, uint64_t(tick)) ? 0 : bad_parse;
    }
    // GetDosTime(const dateTime*, u32* dos): seconds / 2, minutes, hours, day, month, year - 1980.
    case S::rtc_get_dos: {
        uint8_t wire[16];
        if (!c.rdi || !c.rsi || !memory_.read(c.rdi, wire, sizeof(wire))) return bad_pointer;
        const unsigned year = unsigned(get_le(wire, 2)), month = unsigned(get_le(wire + 2, 2)), day = unsigned(get_le(wire + 4, 2));
        const unsigned hour = unsigned(get_le(wire + 6, 2)), minute = unsigned(get_le(wire + 8, 2)), second = unsigned(get_le(wire + 10, 2));
        if (!year || year > 9999) return invalid_year;
        if (!month || month > 12) return invalid_year + 1;
        if (!day || day > days_in_month(year, month)) return invalid_year + 2;
        if (hour > 23) return invalid_year + 3;
        if (minute > 59) return invalid_year + 4;
        if (second > 59) return invalid_year + 5;
        if (get_le(wire + 12, 4) > 999999) return invalid_year + 6;
        const uint32_t dos = (second / 2 & 0x1f) | (minute & 0x3f) << 5 | (hour & 0x1f) << 11 | (day & 0x1f) << 16 |
                             (month & 0x0f) << 21 | ((year - 1980) & 0x7f) << 25;
        uint8_t out[4]; put_le(out, 0, dos, 4);
        return memory_.write(c.rsi, out, 4) ? 0 : bad_pointer;
    }
    // SetDosTime(dateTime*, u32 dos).
    case S::rtc_set_dos: {
        if (!c.rdi) return bad_pointer;
        const uint32_t dos = uint32_t(c.rsi);
        uint8_t wire[16]{};
        put_le(wire, 0, 1980 + (dos >> 25), 2); put_le(wire, 2, dos >> 21 & 0x0f, 2); put_le(wire, 4, dos >> 16 & 0x1f, 2);
        put_le(wire, 6, dos >> 11 & 0x1f, 2); put_le(wire, 8, dos >> 5 & 0x3f, 2); put_le(wire, 10, (dos & 0x1f) * 2, 2);
        return memory_.write(c.rdi, wire, sizeof(wire)) ? 0 : bad_pointer;
    }
    default: return kernel_error(nosys);
    }
}
Error PS4Libkernel::resolve(uint64_t address, size_t& mount, char* relative) const {
    char path[PS4KernelPath::max_path];
    if (!memory_.read_cstring(address, path, sizeof(path))) return fault;
    // A relative path is relative to the process's working directory, /app0
    // (Mortal Kombat Trilogy stats "pancake/SLUS_003.30.hle"). Then absolute
    // virtual paths only. Repeated slashes count as one and "." components as
    // none, as in POSIX (Sleeping Dogs opens "/app0//Data/Audio/SD2/sfx.pck");
    // no ".." components, no control characters or backslashes, no trailing
    // "/" (except a mount root).
    if (!path[0]) return noent;
    if (path[0] != '/') {
        constexpr char cwd[] = "/app0/";
        const size_t given = std::strlen(path);
        if (given + sizeof(cwd) > sizeof(path)) return nametoolong;
        std::memmove(path + sizeof(cwd) - 1, path, given + 1);
        std::memcpy(path, cwd, sizeof(cwd) - 1);
    }
    // Before the checks, so that what they and the mounts see is what is opened.
    size_t length = 0;
    for (const char* from = path; *from; ++from) {
        if (length && path[length - 1] == '/') {
            if (*from == '/') continue;
            if (from[0] == '.' && from[1] == '/') { ++from; continue; }
        }
        path[length++] = *from;
    }
    path[length] = '\0';
    for (size_t i = 1; i < length; ++i) {
        const unsigned char byte = static_cast<unsigned char>(path[i]);
        if (byte < 0x20 || byte == 0x7f || byte == '\\') return inval;
        if (path[i - 1] == '/' && path[i] == '.' &&
            (path[i + 1] == '/' || !path[i + 1] || (path[i + 1] == '.' && (path[i + 2] == '/' || !path[i + 2]))))
            return inval;
    }
    for (size_t m = 0; m < mounts_.size(); ++m) {
        const size_t n = std::strlen(mounts_[m].prefix);
        if (std::strncmp(path, mounts_[m].prefix, n) || (path[n] && path[n] != '/')) continue;
        const char* rest = path + n + (path[n] == '/' ? 1 : 0);
        if (*rest && rest[std::strlen(rest) - 1] == '/') return inval;
        mount = m;
        std::strcpy(relative, rest);
        return mounts_[m].root < 0 ? noent : ok;
    }
    return length > 1 && path[length - 1] == '/' ? inval : noent;
}
int PS4Libkernel::parent(size_t mount, const char* relative, char* leaf, Error& error) const {
    // An update overlay answers for the paths it holds (not the mount root).
    if (mounts_[mount].overlay >= 0 && *relative) {
        Error missing = ok;
        HostFD over(parent_from(mounts_[mount].overlay, relative, leaf, missing));
        struct stat info{};
        if (over.fd >= 0 && ::fstatat(over.fd, leaf, &info, AT_SYMLINK_NOFOLLOW) == 0) {
            error = ok;
            const int result = over.fd; over.fd = -1;
            return result;
        }
    }
    return parent_from(mounts_[mount].root, relative, leaf, error);
}
// The PS4's file system ignores case and the iPhone's does not: a name that
// does not exist is looked up again among the directory's entries, ignoring
// ASCII case (Mortal Kombat: Legacy Kollection opens /app0/video/... and
// /app0/properties/... in lower case). The entry found replaces the name in
// place (same length); the caller still opens it without following links.
static void fold_case(int directory, char* name) {
    struct stat info{};
    if (!*name || ::fstatat(directory, name, &info, AT_SYMLINK_NOFOLLOW) == 0 || errno != ENOENT) return;
    const int listing = ::openat(directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (listing < 0) return;
    DIR* entries = ::fdopendir(listing);
    if (!entries) { ::close(listing); return; }
    const size_t length = std::strlen(name);
    while (const dirent* entry = ::readdir(entries)) {
        if (std::strlen(entry->d_name) == length && ::strncasecmp(entry->d_name, name, length) == 0) {
            std::memcpy(name, entry->d_name, length);
            break;
        }
    }
    ::closedir(entries);
}
int PS4Libkernel::parent_from(int root, const char* relative, char* leaf, Error& error) const {
    // Walk from a held directory descriptor; reject symlinks at EVERY component.
    // Do not canonicalize then reopen a host path (a race can escape the mount).
    HostFD directory(::fcntl(root, F_DUPFD_CLOEXEC, 0));
    if (directory.fd < 0) { error = host_error(errno); return -1; }
    char path[PS4KernelPath::max_path];
    std::strcpy(path, *relative ? relative : ".");
    char* component = path;
    while (char* separator = std::strchr(component, '/')) {
        *separator = '\0';
        fold_case(directory.fd, component);
        const int next = ::openat(directory.fd, component, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0) { error = host_error(errno); return -1; }
        ::close(directory.fd); directory.fd = next;
        component = separator + 1;
    }
    fold_case(directory.fd, component);
    std::strcpy(leaf, component);
    error = ok;
    const int result = directory.fd;
    directory.fd = -1;
    return result;
}
bool PS4Libkernel::writable(uint64_t address, size_t size) const {
    return address && memory_.permitted(address, size, 2) && !memory_.permitted(address, size, 1);
}
PS4Libkernel::File* PS4Libkernel::file(int32_t fd) {
    return fd >= 3 && size_t(fd) < files_.size() && files_[fd].fd >= 0 ? &files_[fd] : nullptr;
}
int64_t PS4Libkernel::open(const PS4KernelCall& c) {
    // FreeBSD flags: access mode (0/1/2), APPEND 8, SYNC 0x80, CREAT 0x200,
    // TRUNC 0x400, EXCL 0x800, DIRECTORY 0x20000.
    const uint32_t flags = uint32_t(c.rsi), access = flags & 3U;
    if (access == 3U) return kernel_error(inval);
    const bool writing = access != 0 || (flags & (0x8U | 0x200U | 0x400U));
    size_t mount = 0;
    char relative[PS4KernelPath::max_path], leaf[PS4KernelPath::max_path];
    Error e = resolve(c.rdi, mount, relative);
    if (e) return kernel_error(e);
    if (writing && !mounts_[mount].writable) return kernel_error(rofs);
    if (flags & ~(3U | 0x8U | 0x80U | 0x200U | 0x400U | 0x800U | 0x20000U)) return kernel_error(notsup);
    size_t slot = 3; // Standard streams are not host stdin/stdout/stderr aliases.
    while (slot < files_.size() && files_[slot].fd >= 0) ++slot;
    if (slot == files_.size()) return kernel_error(mfile);
    HostFD directory(parent(mount, relative, leaf, e));
    if (directory.fd < 0) return kernel_error(e);
    // NONBLOCK avoids blocking on FIFOs/devices before fstat rejects them.
    const int host_flags = (access == 0 ? O_RDONLY : access == 1 ? O_WRONLY : O_RDWR) |
        ((flags & 0x8U) ? O_APPEND : 0) | ((flags & 0x80U) ? O_SYNC : 0) |
        ((flags & 0x200U) ? O_CREAT : 0) | ((flags & 0x400U) ? O_TRUNC : 0) |
        ((flags & 0x800U) ? O_EXCL : 0) | ((flags & 0x20000U) ? O_DIRECTORY : 0) |
        O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
    const int fd = ::openat(directory.fd, leaf, host_flags, 0666);
    if (fd < 0) return kernel_error(host_error(errno));
    struct ::stat info{};
    if (::fstat(fd, &info) != 0) { const Error error = host_error(errno); ::close(fd); return kernel_error(error); }
    if (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode)) { ::close(fd); return kernel_error(notsup); }
    files_[slot] = File{fd, access != 1, access != 0, S_ISDIR(info.st_mode), false, !mounts_[mount].writable, {}, 0};
    return int64_t(slot);
}
int64_t PS4Libkernel::close(int32_t fd) {
    File* f = file(fd);
    if (!f) return kernel_error(badf);
    const int host = f->fd;
    *f = File{};
    // Never retry close after EINTR: the host descriptor may already be released.
    return ::close(host) == 0 ? 0 : kernel_error(host_error(errno));
}
// A PS4 read or write has no size limit of its own: games read whole archives
// (Sleeping Dogs: 20 MB of shaders) in one call. The host transfer goes through
// a bounded buffer, transfer_limit bytes at a time. A short host transfer ends
// the call; an error after some bytes moved returns the count, as POSIX does.
int64_t PS4Libkernel::transfer_in(int fd, uint64_t guest, size_t count, int64_t offset) {
    std::vector<uint8_t> buffer(std::min(count, transfer_limit)); // Before advancing the offset.
    size_t done = 0;
    while (done < count) {
        const size_t part = std::min(count - done, transfer_limit);
        ssize_t got;
        do {
            got = offset < 0 ? ::read(fd, buffer.data(), part) :
                ::pread(fd, buffer.data(), part, off_t(offset + int64_t(done)));
        } while (got < 0 && errno == EINTR);
        if (got < 0) return done ? int64_t(done) : kernel_error(host_error(errno));
        if (got && !memory_.write(guest + done, buffer.data(), size_t(got)))
            return done ? int64_t(done) : kernel_error(fault);
        done += size_t(got);
        if (size_t(got) < part) break;
    }
    return int64_t(done);
}
int64_t PS4Libkernel::transfer_out(int fd, uint64_t guest, size_t count, int64_t offset) {
    std::vector<uint8_t> buffer(std::min(count, transfer_limit));
    size_t done = 0;
    while (done < count) {
        const size_t part = std::min(count - done, transfer_limit);
        if (!memory_.read(guest + done, buffer.data(), part)) return done ? int64_t(done) : kernel_error(fault);
        ssize_t put;
        do {
            put = offset < 0 ? ::write(fd, buffer.data(), part) :
                ::pwrite(fd, buffer.data(), part, off_t(offset + int64_t(done)));
        } while (put < 0 && errno == EINTR);
        if (put < 0) return done ? int64_t(done) : kernel_error(host_error(errno));
        done += size_t(put);
        if (size_t(put) < part) break;
    }
    return int64_t(done);
}
int64_t PS4Libkernel::read(const PS4KernelCall& c) {
    File* f = file(signed32(c.rdi));
    if (!f || !f->readable) return kernel_error(badf);
    if (c.rdx > uint64_t(INT64_MAX)) return kernel_error(inval);
    const size_t count = size_t(c.rdx);
    if (count && !writable(c.rsi, count)) return kernel_error(fault);
    if (f->directory) return kernel_error(isdir);
    if (!count) return 0;
    return transfer_in(f->fd, c.rsi, count, -1);
}
int64_t PS4Libkernel::lseek(const PS4KernelCall& c) {
    File* f = file(signed32(c.rdi));
    if (!f) return kernel_error(badf);
    int whence;
    switch (uint32_t(c.rdx)) {
    case 0: whence = SEEK_SET; break;
    case 1: whence = SEEK_CUR; break;
    case 2: whence = SEEK_END; break;
    default: return kernel_error(inval);
    }
    if (f->directory) {
        // A directory's offset is its position in the dirent records.
        const int64_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? int64_t(f->position) : int64_t(f->entries.size());
        const int64_t offset = signed64(c.rsi);
        if (offset > INT64_MAX - base) return kernel_error(overflow);
        if (offset < -base) return kernel_error(inval);
        const int64_t target = base + offset;
        if (target % 512) return kernel_error(inval);
        f->position = uint64_t(target);
        return target;
    }
    static_assert(sizeof(off_t) == 8, "PS4 requires 64-bit file offsets");
    const off_t result = ::lseek(f->fd, signed64(c.rsi), whence);
    return result < 0 ? kernel_error(host_error(errno)) : int64_t(result);
}
int64_t PS4Libkernel::stat(const PS4KernelCall& c, bool by_descriptor) {
    if (!writable(c.rsi, stat_size)) return kernel_error(fault);
    struct ::stat info{};
    bool read_only = true;
    if (by_descriptor) {
        File* f = file(signed32(c.rdi));
        if (!f) return kernel_error(badf);
        if (::fstat(f->fd, &info) != 0) return kernel_error(host_error(errno));
        read_only = f->read_only_mount;
    } else {
        size_t mount = 0;
        char relative[PS4KernelPath::max_path], leaf[PS4KernelPath::max_path];
        Error e = resolve(c.rdi, mount, relative);
        if (e) return kernel_error(e);
        HostFD directory(parent(mount, relative, leaf, e));
        if (directory.fd < 0) return kernel_error(e);
        if (::fstatat(directory.fd, leaf, &info, AT_SYMLINK_NOFOLLOW) != 0) return kernel_error(host_error(errno));
        if (S_ISLNK(info.st_mode)) return kernel_error(loop);
        if (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode)) return kernel_error(notsup);
        read_only = !mounts_[mount].writable;
    }
    uint8_t wire[stat_size] = {};
    // OrbisKernelStat is 120 bytes; encode fields explicitly, never copy host stat.
    put_le(wire, 0, info.st_dev, 4); put_le(wire, 4, info.st_ino, 4);
    const uint16_t mode = (S_ISDIR(info.st_mode) ? 0040000 : 0100000) |
        (uint16_t(info.st_mode) & 0777U & (read_only ? ~0222U : 0777U));
    put_le(wire, 8, mode, 2); put_le(wire, 10, info.st_nlink, 2);
    put_le(wire, 12, info.st_uid, 4); put_le(wire, 16, info.st_gid, 4);
#if defined(__APPLE__)
    const auto at = info.st_atimespec, mt = info.st_mtimespec, ct = info.st_ctimespec;
    put_le(wire, 104, info.st_birthtimespec.tv_sec, 8);
    put_le(wire, 112, info.st_birthtimespec.tv_nsec, 8);
#else
    const auto at = info.st_atim, mt = info.st_mtim, ct = info.st_ctim;
#endif
    put_le(wire, 24, at.tv_sec, 8); put_le(wire, 32, at.tv_nsec, 8);
    put_le(wire, 40, mt.tv_sec, 8); put_le(wire, 48, mt.tv_nsec, 8);
    put_le(wire, 56, ct.tv_sec, 8); put_le(wire, 64, ct.tv_nsec, 8);
    put_le(wire, 72, info.st_size, 8); put_le(wire, 80, info.st_blocks, 8);
    put_le(wire, 88, info.st_blksize, 4);
    return memory_.write(c.rsi, wire, sizeof(wire)) ? 0 : kernel_error(fault);
}
int64_t PS4Libkernel::file_service(PS4KernelService service, const PS4KernelCall& c) {
    using S = PS4KernelService;
    switch (service) {
    // write(fd, buffer, count) and pwrite(fd, buffer, count, offset). The
    // game's stdout and stderr (1, 2) go to the engine's standard error.
    case S::write: case S::pwrite: {
        if (c.rdx > uint64_t(INT64_MAX)) return kernel_error(inval);
        if (service == S::pwrite && signed64(c.rcx) < 0) return kernel_error(inval);
        const size_t count = size_t(c.rdx);
        const int32_t fd = signed32(c.rdi);
        if ((fd == 1 || fd == 2) && service == S::write) {
            // Console output stays one bounded copy.
            if (count > transfer_limit) return kernel_error(inval);
            std::vector<uint8_t> buffer(count);
            if (count && !memory_.read(c.rsi, buffer.data(), count)) return kernel_error(fault);
            if (count) std::fwrite(buffer.data(), 1, count, stderr);
            // The last bytes, for the session report: a game's own message
            // usually says why it stops.
            console_.insert(console_.end(), buffer.begin(), buffer.begin() + std::ptrdiff_t(count));
            if (console_.size() > console_limit) console_.erase(console_.begin(), console_.end() - std::ptrdiff_t(console_limit));
            return int64_t(count);
        }
        File* f = file(fd);
        if (!f || !f->writable) return kernel_error(badf);
        if (f->directory) return kernel_error(isdir);
        if (!count) return 0;
        return transfer_out(f->fd, c.rsi, count, service == S::write ? -1 : signed64(c.rcx));
    }
    // pread(fd, buffer, count, offset).
    case S::pread: {
        File* f = file(signed32(c.rdi));
        if (!f || !f->readable) return kernel_error(badf);
        if (c.rdx > uint64_t(INT64_MAX) || signed64(c.rcx) < 0) return kernel_error(inval);
        const size_t count = size_t(c.rdx);
        if (count && !writable(c.rsi, count)) return kernel_error(fault);
        if (f->directory) return kernel_error(isdir);
        if (!count) return 0;
        return transfer_in(f->fd, c.rsi, count, signed64(c.rcx));
    }
    case S::fsync: {
        File* f = file(signed32(c.rdi));
        if (!f) return kernel_error(badf);
        return ::fsync(f->fd) == 0 ? 0 : kernel_error(host_error(errno));
    }
    case S::ftruncate: {
        File* f = file(signed32(c.rdi));
        if (!f || !f->writable) return kernel_error(badf);
        if (signed64(c.rsi) < 0) return kernel_error(inval);
        return ::ftruncate(f->fd, off_t(c.rsi)) == 0 ? 0 : kernel_error(host_error(errno));
    }
    // Path operations, on writable mounts only.
    case S::truncate: case S::mkdir: case S::rmdir: case S::unlink: case S::rename: {
        size_t mount = 0, other = 0;
        char relative[PS4KernelPath::max_path], leaf[PS4KernelPath::max_path];
        char relative2[PS4KernelPath::max_path], leaf2[PS4KernelPath::max_path];
        Error e = resolve(c.rdi, mount, relative);
        if (e) return kernel_error(e);
        if (!mounts_[mount].writable) return kernel_error(rofs);
        if (!*relative && service != S::truncate) return kernel_error(service == S::mkdir ? exist : busy);
        HostFD directory(parent(mount, relative, leaf, e));
        if (directory.fd < 0) return kernel_error(e);
        int result = -1;
        switch (service) {
        case S::truncate: {
            if (signed64(c.rsi) < 0) return kernel_error(inval);
            HostFD target(::openat(directory.fd, leaf, O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
            if (target.fd < 0) return kernel_error(host_error(errno));
            struct ::stat info{};
            if (::fstat(target.fd, &info) != 0) return kernel_error(host_error(errno));
            if (!S_ISREG(info.st_mode)) return kernel_error(notsup);
            result = ::ftruncate(target.fd, off_t(c.rsi));
            break;
        }
        case S::mkdir: result = ::mkdirat(directory.fd, leaf, 0777); break;
        case S::rmdir: result = ::unlinkat(directory.fd, leaf, AT_REMOVEDIR); break;
        case S::unlink: result = ::unlinkat(directory.fd, leaf, 0); break;
        default: { // rename(from, to): both in the same writable mount.
            e = resolve(c.rsi, other, relative2);
            if (e) return kernel_error(e);
            if (other != mount) return kernel_error(xdev);
            if (!*relative2) return kernel_error(busy);
            HostFD directory2(parent(other, relative2, leaf2, e));
            if (directory2.fd < 0) return kernel_error(e);
            result = ::renameat(directory.fd, leaf, directory2.fd, leaf2);
        }
        }
        return result == 0 ? 0 : kernel_error(host_error(errno));
    }
    // getdirentries(fd, buffer, bytes, s64* base): whole 512-byte blocks of
    // FreeBSD dirent records {u32 fileno; u16 reclen; u8 type; u8 namlen;
    // name}, each record 4-byte aligned and the last of a block stretched to
    // its end (as shadPS4's NormalDirectory).
    case S::getdirentries: {
        File* f = file(signed32(c.rdi));
        if (!f) return kernel_error(badf);
        if (!f->directory) return kernel_error(inval);
        if (c.rdx < 512 || c.rdx > transfer_limit) return kernel_error(inval);
        if (c.rcx && !writable(c.rcx, 8)) return kernel_error(fault);
        if (!f->listed) {
            const int copy = ::fcntl(f->fd, F_DUPFD_CLOEXEC, 0);
            if (copy < 0) return kernel_error(host_error(errno));
            struct Listing {
                DIR* value;
                ~Listing() { if (value) ::closedir(value); }
            } listing{::fdopendir(copy)};
            if (!listing.value) { const Error error = host_error(errno); ::close(copy); return kernel_error(error); }
            ::rewinddir(listing.value);
            std::vector<uint8_t> entries;
            size_t offset = 0, ceiling = 0, last = 0;
            uint32_t number = 1;
            for (;;) {
                errno = 0;
                const dirent* entry = ::readdir(listing.value);
                if (!entry) {
                    if (errno) return kernel_error(host_error(errno));
                    break;
                }
                const size_t length = std::strlen(entry->d_name);
                if (length > 255) continue;
                const size_t record = (8 + length + 1 + 3) & ~size_t{3};
                if (offset + record > ceiling) {
                    if (ceiling) put_le(entries.data(), last + 4, get_le(entries.data() + last + 4, 2) + (ceiling - offset), 2);
                    offset = ceiling;
                    ceiling += 512;
                    entries.resize(ceiling, 0);
                }
                last = offset;
                put_le(entries.data(), offset, number++, 4);
                put_le(entries.data(), offset + 4, record, 2);
                entries[offset + 6] = entry->d_type == DT_DIR ? 4 : entry->d_type == DT_REG ? 8 :
                    entry->d_type == DT_LNK ? 10 : 0; // FreeBSD DT_DIR / DT_REG / DT_LNK / DT_UNKNOWN.
                entries[offset + 7] = uint8_t(length);
                std::memcpy(entries.data() + offset + 8, entry->d_name, length);
                offset += record;
            }
            if (ceiling) put_le(entries.data(), last + 4, get_le(entries.data() + last + 4, 2) + (ceiling - offset), 2);
            f->entries = std::move(entries);
            f->listed = true;
        }
        const uint64_t start = std::min<uint64_t>(f->position, f->entries.size());
        const uint64_t count = std::min<uint64_t>(c.rdx & ~uint64_t{511}, f->entries.size() - start);
        if (count && !writable(c.rsi, size_t(count))) return kernel_error(fault);
        if (c.rcx) {
            uint8_t wire[8];
            put_le(wire, 0, start, 8);
            if (!memory_.write(c.rcx, wire, 8)) return kernel_error(fault);
        }
        if (count && !memory_.write(c.rsi, f->entries.data() + start, size_t(count))) return kernel_error(fault);
        f->position = start + count;
        return int64_t(count);
    }
    default: return kernel_error(nosys);
    }
}
int64_t PS4Libkernel::mmap(const PS4KernelCall& c) {
    if (!dynamic_) return kernel_error(nosys);
    // The seventh System V argument is at entry RSP+8, after return address.
    uint8_t pointer[8];
    if (!c.rsp || c.rsp > UINT64_MAX - 8 || !memory_.read(c.rsp + 8, pointer, 8))
        return kernel_error(fault);
    const uint64_t output = get_le(pointer, 8);
    if (!writable(output, 8)) return kernel_error(fault);
    uint64_t mapped = 0;
    const Error e = dynamic_->map(c.rdi, c.rsi, uint32_t(c.rdx), uint32_t(c.rcx),
                                 signed32(c.r8), signed64(c.r9), mapped);
    if (e) return kernel_error(e);
    put_le(pointer, 0, mapped, 8);
    if (!memory_.write(output, pointer, 8)) {
        dynamic_->unmap(mapped, c.rsi);
        return kernel_error(fault);
    }
    return 0;
}
int64_t PS4Libkernel::clock(const PS4KernelCall& c, bool resolution) {
    clockid_t id;
    switch (uint32_t(c.rdi)) {
    case 0: id = CLOCK_REALTIME; break;
    case 4: id = CLOCK_MONOTONIC; break;
    default: return kernel_error(inval);
    }
    if (!writable(c.rsi, 16)) return kernel_error(fault);
    timespec time{};
    const int result = resolution ? ::clock_getres(id, &time) : ::clock_gettime(id, &time);
    if (result != 0) return kernel_error(host_error(errno));
    uint8_t wire[16]{};
    put_le(wire, 0, time.tv_sec, 8); put_le(wire, 8, time.tv_nsec, 8);
    return memory_.write(c.rsi, wire, sizeof(wire)) ? 0 : kernel_error(fault);
}
int64_t PS4Libkernel::gettimeofday(uint64_t output) {
    if (!writable(output, 16)) return kernel_error(fault);
    timeval time{};
    if (::gettimeofday(&time, nullptr) != 0) return kernel_error(host_error(errno));
    uint8_t wire[16]{};
    put_le(wire, 0, time.tv_sec, 8); put_le(wire, 8, time.tv_usec, 8);
    return memory_.write(output, wire, sizeof(wire)) ? 0 : kernel_error(fault);
}
int64_t PS4Libkernel::posix_result(int64_t result, uint64_t thread) {
    // Orbis kernel errors are kernel_error(1..) = -(0x7ffe0000 - e).
    constexpr int64_t first = -int64_t(0x7ffe0000) + 1, last = -int64_t(0x7ffe0000) + 0xffff;
    if (result < first || result > last) return result;
    const size_t index = threads_.index(thread);
    if (errno_table_ && index < errno_table_size_ / 8) {
        uint8_t wire[4];
        put_le(wire, 0, uint64_t(result + 0x7ffe0000), 4);
        (void)memory_.write(errno_table_ + index * 8, wire, sizeof(wire));
    }
    return -1;
}
int64_t PS4Libkernel::invoke(PS4KernelService service, const PS4KernelCall& c, uint64_t thread, bool posix) {
    bool handled = false;
    int64_t result = extended(service, c, thread, handled);
    if (!handled) result = invoke_service(service, c, thread);
    return posix ? posix_result(result, thread) : result;
}
int64_t PS4Libkernel::extended(PS4KernelService service, const PS4KernelCall& c, uint64_t thread, bool& handled) {
    handled = true;
    auto write = [&](uint64_t address, uint64_t value, size_t width) {
        uint8_t wire[8];
        put_le(wire, 0, value, width);
        return address && memory_.write(address, wire, width);
    };
    using S = PS4KernelService;
    switch (service) {
    case S::user_initialize: return user_service_.initialize(c.rdi);
    case S::pad_init: return pad_.initialize();
    case S::gnm_draw_auto: return gnm_.draw_auto(c.rdi,uint32_t(c.rsi),uint32_t(c.rdx),uint32_t(c.rcx));
    case S::gnm_submit:
    case S::gnm_submit_flip: {
        // Flip arguments after the VideoOut handle (R9): buffer index, flip
        // mode and flip argument, the seventh to ninth System V arguments.
        uint8_t stack[24];
        const bool flip = service == S::gnm_submit_flip;
        if (flip && !graphics_.null_backend()) return PS4GnmQueue::error(0x3fff);
        if (flip && (!c.rsp || c.rsp > UINT64_MAX - 32 || !memory_.read(c.rsp + 8, stack, sizeof(stack))))
            return PS4GnmQueue::error(0x1000);
        uint32_t interrupts = 0;
        PS4GnmQueue::PreparedFlip prepared;
        const int64_t result = graphics_.submit(uint32_t(c.rdi),c.rsi,c.rdx,c.rcx,c.r8,&interrupts,
                                                flip ? &prepared : nullptr);
        if (result) return result;
        if (interrupts) threads_.graphics_interrupt();
        if (!flip) return 0;
        // The host backend presents the GPU-rendered target: no CPU copy.
        const int64_t shown = videoout_.submit(c.r9, signed32(get_le(stack, 4)), signed32(get_le(stack + 8, 4)),
                                               get_le(stack + 16, 8), !graphics_.host_backend(), true);
        // The host presents asynchronously, so the previous flip may still be
        // pending. Skip this image rather than fail: the game ignores the error
        // and spins forever on the prepareFlip label (Sonic Mania after its
        // first flip on the iPhone).
        if (shown == PS4VideoOut::error(0x12)) videoout_.count_dropped();
        else if (shown) videoout_.count_refused(shown);
        // The work is already retired: what prepareFlip asks for happens at
        // the flip's vblank, even for a flip VideoOut refused (a bad buffer
        // index or mode): its error is returned, but a game that ignores it
        // and spins on the label (Sleeping Dogs' render thread polls a label
        // between usleeps) would otherwise wait forever.
        if (!videoout_.flip_at_vblank(prepared.label, prepared.address, prepared.value, prepared.interrupt))
            return PS4GnmQueue::error(0x1000);
        return shown && shown != PS4VideoOut::error(0x12) ? shown : 0;
    }
    case S::gnm_allowed: return graphics_.allowed();
    case S::gnm_done: return graphics_.done();
    case S::gnm_draw_index: return gnm_.draw_index(c.rdi,uint32_t(c.rsi),uint32_t(c.rdx),c.rcx,uint32_t(c.r8));
    case S::gnm_vgt: return gnm_.vgt(c.rdi,uint32_t(c.rsi),uint32_t(c.rdx),uint32_t(c.rcx),uint32_t(c.r8));
    case S::gnm_vs: return gnm_.vs(c.rdi,uint32_t(c.rsi),c.rdx,uint32_t(c.rcx));
    case S::gnm_ps350: return gnm_.ps350(c.rdi,uint32_t(c.rsi),c.rdx);
    case S::gnm_cs: return gnm_.cs(c.rdi,uint32_t(c.rsi),c.rdx,uint32_t(c.rcx));
    case S::gnm_dispatch: return gnm_.dispatch(c.rdi,uint32_t(c.rsi),uint32_t(c.rdx),uint32_t(c.rcx),uint32_t(c.r8),uint32_t(c.r9));
    case S::gnm_embedded_vs: return gnm_.embedded_vs(c.rdi,uint32_t(c.rsi),uint32_t(c.rdx));
    case S::gnm_wait_flip: return gnm_.wait_flip_done(c.rdi,uint32_t(c.rsi));
    case S::gnm_push_marker: return gnm_.push_marker(c.rdi,uint32_t(c.rsi),c.rdx);
    case S::gnm_pop_marker: return gnm_.pop_marker(c.rdi,uint32_t(c.rsi));
    case S::gnm_init350: return gnm_.init_default_state350(c.rdi,uint32_t(c.rsi));
    case S::gnm_ps: return gnm_.ps(c.rdi,uint32_t(c.rsi),c.rdx);
    case S::gnm_cs_plain: return gnm_.cs(c.rdi,uint32_t(c.rsi),c.rdx,0);
    case S::gnm_draw_index_offset: return gnm_.draw_index_offset(c.rdi,uint32_t(c.rsi),uint32_t(c.rdx),uint32_t(c.rcx),uint32_t(c.r8));
    // Draw(Index)Indirect(cmdbuf, size, data_offset, stage, vertex_sgpr, instance_sgpr, flags):
    // flags is the seventh argument, on the stack.
    case S::gnm_draw_indirect: case S::gnm_draw_index_indirect: {
        uint8_t stack[8]{};
        const uint32_t flags = c.rsp && memory_.read(c.rsp + 8, stack, 4) ? uint32_t(get_le(stack, 4)) : 0;
        return gnm_.draw_indirect(c.rdi,uint32_t(c.rsi),uint32_t(c.rdx),uint32_t(c.rcx),uint32_t(c.r8),uint32_t(c.r9),
                                  flags, service == S::gnm_draw_index_indirect);
    }
    case S::gnm_draw_indirect_multi: case S::gnm_draw_index_indirect_multi: {
        uint8_t stack[16]{};
        const bool read = c.rsp && memory_.read(c.rsp + 8, stack, sizeof stack);
        return gnm_.draw_indirect_multi(c.rdi,uint32_t(c.rsi),uint32_t(c.rdx),uint32_t(c.rcx),uint32_t(c.r8),uint32_t(c.r9),
                                        read ? uint32_t(get_le(stack, 4)) : 0, read ? uint32_t(get_le(stack + 8, 4)) : 0,
                                        service == S::gnm_draw_index_indirect_multi);
    }
    case S::gnm_dispatch_indirect: return gnm_.dispatch_indirect(c.rdi,uint32_t(c.rsi),uint32_t(c.rdx),uint32_t(c.rcx));
    case S::gnm_dispatch_init: return gnm_.dispatch_init_default_state(c.rdi,uint32_t(c.rsi));
    case S::gnm_context_init: return gnm_.init_context_state(c.rdi,uint32_t(c.rsi),0x20);
    case S::gnm_context_init400: return gnm_.init_context_state(c.rdi,uint32_t(c.rsi),0x100);
    case S::gnm_reset_vgt: return gnm_.reset_vgt(c.rdi,uint32_t(c.rsi));
    case S::gnm_set_marker: return gnm_.set_marker(c.rdi,uint32_t(c.rsi),c.rdx);
    case S::gnm_clock: return 800000000; // Base PS4 GPU clock.
    case S::gnm_unsupported: return signed32(0x8eee00ffU);
    // CreateWorkloadStream(name, u32* stream), BeginWorkload(stream, u64*
    // workload), EndWorkload(workload): shadPS4's values (streams below 16).
    case S::gnm_workload_stream: return c.rdi && c.rsi && write(c.rsi, 1, 4) ? 0 : 3;
    case S::gnm_workload_begin:
        if (!c.rsi) return 3;
        return write(c.rsi, uint32_t(c.rdi) < 16 ? 1 : 0, 8) ? (uint32_t(c.rdi) > 15 ? 1 : 0) : 3;
    case S::gnm_workload_end: return c.rdi ? (((c.rdi >> 56) & 0xff) > 15 ? 2 : 0) : 2;
    // Submit(AndFlip)CommandBuffersForWorkload(workload, count, ...): the
    // same submissions after the workload, so every argument moves one
    // register (and the flip's stack arguments one slot) down.
    case S::gnm_submit_workload: case S::gnm_submit_flip_workload: {
        PS4KernelCall shifted{c.rsi, c.rdx, c.rcx, c.r8, c.r9, 0, c.rsp ? c.rsp + 8 : 0};
        if (service == S::gnm_submit_flip_workload) {
            uint8_t handle[8];
            if (!c.rsp || !memory_.read(c.rsp + 8, handle, 8)) return PS4GnmQueue::error(0x1000);
            shifted.r9 = get_le(handle, 4);
        }
        bool nested = false;
        return extended(service == S::gnm_submit_workload ? S::gnm_submit : S::gnm_submit_flip, shifted, thread, nested);
    }
    // MapComputeQueue(pipe, queue, ring, ring dwords, u32* read pointer[,
    // priority]): 7 pipes of 8 queues, a 256-byte aligned ring; the vqid.
    case S::gnm_map_compute: {
        const uint32_t pipe = uint32_t(c.rdi), queue = uint32_t(c.rsi), size = uint32_t(c.rcx);
        if (pipe >= 7) return signed32(0x80d17000U);
        if (queue >= 8) return signed32(0x80d17001U);
        if (!c.rdx || (c.rdx & 0xff)) return signed32(0x80d17003U);
        if (!size || (size & (size - 1))) return signed32(0x80d17002U);
        if (!c.r8 || (c.r8 & 3)) return signed32(0x80d17004U);
        std::lock_guard<std::mutex> guard(lock_);
        auto& q = compute_[pipe * 8 + queue];
        q = {c.rdx, c.r8, size, 0};
        return write(c.r8, 0, 4) ? int64_t(pipe * 8 + queue + 1) : kernel_error(fault);
    }
    case S::gnm_unmap_compute: {
        std::lock_guard<std::mutex> guard(lock_);
        if (c.rdi && c.rdi <= compute_.size()) compute_[c.rdi - 1] = {};
        return 0;
    }
    // DingDong(vqid, next offset in dwords): the ring's new commands, up to
    // two spans when it wraps; the read pointer then reaches the offset.
    case S::gnm_ding_dong: {
        std::lock_guard<std::mutex> guard(lock_);
        if (!c.rdi || c.rdi > compute_.size() || !compute_[c.rdi - 1].ring) return 0;
        auto& q = compute_[c.rdi - 1];
        const uint32_t next = uint32_t(c.rsi);
        if (next > q.size) return 0;
        int64_t interrupts = 0;
        auto span = [&](uint32_t from, uint32_t to) {
            if (to > from) { const int64_t raised = graphics_.compute(q.ring + uint64_t(from) * 4, uint64_t(to - from) * 4); if (raised > 0) interrupts += raised; }
        };
        if (next >= q.offset) span(q.offset, next);
        else { span(q.offset, q.size); span(0, next); }
        q.offset = next == q.size ? 0 : next;
        if (interrupts) threads_.graphics_interrupt();
        return write(q.read_pointer, next, 4) ? 0 : kernel_error(fault);
    }
    case S::gnm_tessellation_offchip: return 0x800000;
    case S::gnm_ls: return gnm_.ls(c.rdi,uint32_t(c.rsi),c.rdx,uint32_t(c.rcx));
    case S::gnm_hs: case S::gnm_hs_update: return gnm_.hs(c.rdi,uint32_t(c.rsi),c.rdx,uint32_t(c.rcx),service == S::gnm_hs_update);
    case S::gnm_es: return gnm_.es(c.rdi,uint32_t(c.rsi),c.rdx,uint32_t(c.rcx));
    case S::gnm_gs: return gnm_.gs(c.rdi,uint32_t(c.rsi),c.rdx);
    case S::gnm_push_color_marker: return gnm_.push_color_marker(c.rdi,uint32_t(c.rsi),c.rdx);
    case S::gnm_set_color_marker: case S::gnm_embedded_ps: return gnm_.nop_fill(c.rdi,uint32_t(c.rsi),0);
    case S::gnm_ding_dong_marker: return gnm_.nop_fill(c.rdi,uint32_t(c.rsi),4);
    case S::gnm_compute_wait_address:
        return gnm_.compute_wait_address(c.rdi,uint32_t(c.rsi),c.rdx,uint32_t(c.rcx),uint32_t(c.r8),uint32_t(c.r9));
    case S::gnm_compute_wait_semaphore: return gnm_.compute_wait_semaphore(c.rdi,uint32_t(c.rsi),c.rdx,uint32_t(c.rcx));
    case S::gnm_dispatch_indirect_mec: return gnm_.dispatch_indirect_mec(c.rdi,uint32_t(c.rsi),c.rdx,uint32_t(c.rcx));
    case S::process_id: return 1;
    // AttrGetschedparam(attr*, sched_param*): the default priority.
    case S::attr_getschedparam: return c.rdi && c.rsi && write(c.rsi, 700, 4) ? 0 : kernel_error(inval);
    // GetSchedparam(thread, int* policy, sched_param*): SCHED_OTHER, priority 700.
    case S::thread_getschedparam: return c.rsi && c.rdx && write(c.rsi, 2, 4) && write(c.rdx, 700, 4) ? 0 : kernel_error(inval);
    // MutexReltimedlockNp(mutex*, microseconds): tries until the delay runs out.
    case S::mutex_reltimedlock: {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(c.rsi);
        for (;;) {
            const Error e = threads_.trylock(c.rdi, thread);
            if (e != busy) return kernel_error(e);
            if (std::chrono::steady_clock::now() >= deadline) return kernel_error(timedout);
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }
    // pthread_mutex_timedlock(mutex*, abstime*) and the rwlock timed locks:
    // tried until the deadline.
    case S::mutex_timedlock_abs: case S::rwlock_rd_abs: case S::rwlock_wr_abs: case S::rwlock_rd_us: case S::rwlock_wr_us: {
        std::chrono::system_clock::time_point deadline;
        if (service == S::rwlock_rd_us || service == S::rwlock_wr_us)
            deadline = std::chrono::system_clock::now() + std::chrono::microseconds(uint32_t(c.rsi));
        else if (const Error e = timespec_deadline(memory_, c.rsi, false, deadline))
            return kernel_error(e);
        const bool writer = service == S::rwlock_wr_abs || service == S::rwlock_wr_us;
        for (;;) {
            const Error e = service == S::mutex_timedlock_abs ? threads_.trylock(c.rdi, thread)
                                                               : threads_.rwlock_lock(c.rdi, thread, writer, false);
            if (e != busy) return kernel_error(e);
            if (std::chrono::system_clock::now() >= deadline) return kernel_error(timedout);
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }
    // Attributes: pthread_attr_setstack(attr, addr, size) keeps the size;
    // getstack(attr, void** addr, size_t* size) gives no address.
    case S::attr_setstack: return kernel_error(threads_.attr_set_stack(c.rdi, c.rdx));
    case S::attr_getstack:
        if (!c.rsi || !write(c.rsi, 0, 8)) return kernel_error(inval);
        return kernel_error(threads_.attr_get_stack(c.rdi, c.rdx));
    case S::attr_getguardsize: return c.rsi && write(c.rsi, 0x1000, 8) ? 0 : kernel_error(inval);
    case S::attr_getpolicy: return c.rsi && write(c.rsi, 2, 4) ? 0 : kernel_error(inval);  // SCHED_OTHER
    case S::attr_getinherit: return c.rsi && write(c.rsi, 4, 4) ? 0 : kernel_error(inval); // PTHREAD_INHERIT_SCHED
    // Getters whose value is 0: protocol, process-shared, clock, scope, rwlock kind.
    case S::out_zero: return c.rsi && write(c.rsi, 0, 4) ? 0 : kernel_error(inval);
    // scePthreadGetname(thread, char name[32]).
    case S::app_content_space: return c.rsi && write(c.rsi, 4ull << 20, 8) ? 0 : kernel_error(inval);
    case S::net_mac_address: {
        const uint8_t mac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
        return c.rdi && memory_.write(c.rdi, mac, sizeof(mac)) ? 0 : kernel_error(inval);
    }
    case S::net_ether_ntostr: {
        // EtherNtostr(addr, char* out, size): "xx:xx:xx:xx:xx:xx" from the address.
        uint8_t mac[6] = {};
        if (!c.rdi || !c.rsi || c.rdx < 18 || !memory_.read(c.rdi, mac, sizeof(mac))) return kernel_error(inval);
        char text[18];
        std::snprintf(text, sizeof text, "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        return memory_.write(c.rsi, text, sizeof(text)) ? 0 : kernel_error(fault);
    }
    case S::thread_getname: {
        const uint8_t empty[32] = {};
        return c.rsi && memory_.write(c.rsi, empty, sizeof(empty)) ? 0 : kernel_error(fault);
    }
    // POSIX semaphores: sem_t holds a kernel semaphore's handle.
    case S::sem_init:
        if (c.rsi) return kernel_error(notsup); // Shared between processes.
        if (c.rdx > uint64_t(INT32_MAX)) return kernel_error(inval);
        return kernel_error(threads_.sema_create(c.rdi, 0, signed32(c.rdx), INT32_MAX));
    case S::sem_destroy: case S::sem_wait: case S::sem_post:
    case S::sem_timedwait: case S::sem_trywait: case S::sem_getvalue: case S::psem_timedwait: {
        uint8_t cell[8];
        if (!c.rdi || !memory_.read(c.rdi, cell, sizeof(cell))) return kernel_error(inval);
        const uint64_t handle = get_le(cell, 8);
        if (service == S::sem_destroy) return kernel_error(threads_.sema_delete(handle));
        if (service == S::sem_post) return kernel_error(threads_.sema_signal(handle, 1));
        // sem_trywait: EAGAIN when the count is 0.
        if (service == S::sem_trywait) {
            const Error e = threads_.sema_wait(handle, 1, 0, true);
            return kernel_error(e == busy ? again : e);
        }
        // sem_getvalue(sem, int*).
        if (service == S::sem_getvalue) {
            int32_t value = 0;
            if (const Error e = threads_.sema_value(handle, value)) return kernel_error(e);
            uint8_t wire[4];
            put_le(wire, 0, uint32_t(value), 4);
            return c.rsi && memory_.write(c.rsi, wire, 4) ? 0 : kernel_error(fault);
        }
        // scePthreadSemTimedwait(sem, u32 usec): relative.
        if (service == S::psem_timedwait)
            return kernel_error(threads_.sema_wait_until(handle, std::chrono::system_clock::now() + std::chrono::microseconds(uint32_t(c.rsi))));
        // sem_timedwait(sem, const struct timespec* abstime): CLOCK_REALTIME.
        if (service == S::sem_timedwait) {
            uint8_t spec[16];
            if (!c.rsi || !memory_.read(c.rsi, spec, sizeof(spec))) return kernel_error(fault);
            const int64_t seconds = int64_t(get_le(spec, 8)), nanos = int64_t(get_le(spec + 8, 8));
            if (nanos < 0 || nanos >= 1000000000) return kernel_error(inval);
            // Far deadlines (a game passing INT64_MAX) are capped to a day from now.
            const auto now = std::chrono::system_clock::now();
            const auto cap = now + std::chrono::hours(24);
            const int64_t capSeconds = std::chrono::duration_cast<std::chrono::seconds>(cap.time_since_epoch()).count();
            const auto deadline = seconds < 0 ? now : seconds >= capSeconds ? cap :
                std::chrono::system_clock::time_point(std::chrono::duration_cast<std::chrono::system_clock::duration>(
                    std::chrono::seconds(seconds) + std::chrono::nanoseconds(nanos)));
            return kernel_error(threads_.sema_wait_until(handle, deadline));
        }
        return kernel_error(threads_.sema_wait(handle, 1, 0, false));
    }
    // sceNetGetRandom(u32*): a random word. ORBIS_NET_EINVAL without one.
    case S::net_random: {
        if (!c.rdi) return signed32(0x80410116U);
        std::random_device device;
        return write(c.rdi, uint32_t(device()), 4) ? 0 : signed32(0x80410116U);
    }
    // sceNetGetSystemTime(u64*): the process time in microseconds (void).
    case S::net_system_time: {
        const uint64_t now = monotonic_us();
        if (c.rdi) (void)write(c.rdi, now >= started_us_ ? now - started_us_ : 0, 8);
        return 0;
    }
    // sceNetUsleep(s32 microseconds): as sceKernelUsleep; negative: EINVAL.
    case S::net_usleep:
        if (signed32(c.rdi) < 0) return signed32(0x80410116U);
        return kernel_error(threads_.sleep(uint32_t(c.rdi)));
    // pthread_cleanup_push(routine, argument), and __pthread_cleanup_push_imp
    // with the caller's buffer third (libkernel keeps the stack itself, so
    // the buffer is left alone). A full stack drops its oldest handler.
    case S::cleanup_push: {
        if (!c.rdi) return 0;
        std::lock_guard<std::mutex> guard(cleanups_lock_);
        auto& stack = cleanups_[thread];
        if (stack.size() >= cleanup_limit) stack.erase(stack.begin());
        stack.emplace_back(c.rdi, c.rsi);
        return 0;
    }
    // sceNpMutexInit / sceNpLwMutexInit(mutex, name, flags): bit 0 makes it
    // recursive. sceNpCondInit(cond, name, flags).
    case S::np_mutex_init:
        if (!threads_.known(thread)) return kernel_error(inval);
        return kernel_error(threads_.init_typed(c.rdi, (c.rdx & 1) ? PS4Threads::recursive : PS4Threads::error_check, c.rsi));
    case S::np_cond_init:
        return threads_.known(thread) ? kernel_error(threads_.cond_init(c.rdi, 0, c.rsi)) : kernel_error(inval);
    // sceNpCondTimedwait(cond, mutex, usec): 0 waits for good; a timeout is
    // libSceNpCommon's own error.
    case S::np_cond_timedwait: {
        const Error e = threads_.cond_wait(c.rdi, c.rsi, thread, uint32_t(c.rdx) != 0, uint32_t(c.rdx));
        return e == timedout ? signed32(0x8055800BU) : kernel_error(e);
    }
    // SceNpId: online ID text[16], terminator, 3 padding bytes, opt[8],
    // reserved[8]. CmpNpId(a, b): 0 or NOT_MATCH; CmpNpIdInOrder(a, b, int*
    // order): -1, 0 or 1; CmpOnlineId(a, b). The text compares as strncmp.
    case S::np_cmp_npid: case S::np_cmp_npid_order: case S::np_cmp_online_id: {
        const bool order = service == S::np_cmp_npid_order;
        const size_t size = service == S::np_cmp_online_id ? 16 : 36;
        uint8_t a[36]{}, b[36]{};
        if (!c.rdi || !c.rsi || (order && !c.rdx)) return signed32(0x80550003U);
        if (!memory_.read(c.rdi, a, size) || !memory_.read(c.rsi, b, size)) return signed32(0x80550003U);
        int compare = 0;
        for (size_t k = 0; k < 16 && !compare; ++k) {
            compare = int(a[k]) - int(b[k]);
            if (!a[k]) break;
        }
        for (size_t k = 20; k < size && !compare; ++k) compare = int(a[k]) - int(b[k]);
        if (!order) return compare ? signed32(0x80550609U) : 0;
        return write(c.rdx, uint32_t(compare < 0 ? -1 : compare > 0 ? 1 : 0), 4) ? 0 : signed32(0x80550003U);
    }
    // sceNpGetPlatformType(npid): from opt[4..7], "ps3", "psp2" or "ps4" (1-3),
    // 0 for none.
    case S::np_platform_type: {
        uint8_t opt[4]{};
        if (!c.rdi || !memory_.read(c.rdi + 24, opt, sizeof opt)) return signed32(0x80550003U);
        if (!opt[0]) return 0;
        const uint32_t tag = uint32_t(get_le(opt, 4));
        return tag == 0x00337370 ? 1 : tag == 0x32707370 ? 2 : tag == 0x00347370 ? 3 : signed32(0x80550004U);
    }
    // sceNpGetSdkVersion(char[8]): the system version, "9.00".
    case S::np_sdk_version: {
        static const char text[] = "9.00";
        return c.rdi && memory_.write(c.rdi, text, sizeof text) ? 0 : kernel_error(fault);
    }
    // sceNpGetSystemClockUsec(int64*): the monotonic clock.
    case S::np_clock_usec:
        return write(c.rdi, monotonic_us(), 8) ? 0 : kernel_error(fault);
    // sceNpIntIsValidOnlineId(id): 3 to 16 letters, digits, '-' or '_',
    // starting with a letter or digit, terminated. 1 or 0.
    case S::np_valid_online_id: {
        uint8_t id[17]{};
        if (!c.rdi || !memory_.read(c.rdi, id, sizeof id) || id[16]) return 0;
        size_t length = 0;
        while (length < 16 && id[length]) ++length;
        if (length < 3 || !std::isalnum(id[0])) return 0;
        for (size_t k = 1; k < length; ++k)
            if (!std::isalnum(id[k]) && id[k] != '_' && id[k] != '-') return 0;
        return 1;
    }
    // libSceFont (maxps4_ps4_font.h). Float arguments: c.xmm, in order.
    case S::font_memory_init: {
        uint8_t seventh[8]{};
        if (c.rsp) (void)memory_.read(c.rsp + 8, seventh, sizeof seventh);
        return font_.memory_init(c.rdi, c.rsi, c.rdx, c.rcx, c.r8, c.r9, get_le(seventh, 8));
    }
    case S::font_memory_term: return font_.memory_term(c.rdi);
    case S::font_select_library: return int64_t(font_.select(0));
    case S::font_select_renderer: return int64_t(font_.select(1));
    case S::font_select_glyphs: return int64_t(font_.select(2));
    case S::font_create_library: return font_.create_library(c.rdi, c.rdx);
    case S::font_create_library_edition: return font_.create_library(c.rdi, c.rcx);
    case S::font_create_renderer: return font_.create_renderer(c.rdi, c.rdx);
    case S::font_create_renderer_edition: return font_.create_renderer(c.rdi, c.rcx);
    case S::font_destroy_library: return font_.destroy_library(c.rdi);
    case S::font_destroy_renderer: return font_.destroy_renderer(c.rdi);
    case S::font_library_call: return font_.library_call(c.rdi);
    case S::font_open_set: return font_.open_set(c.rdi, uint32_t(c.rsi), c.r8);
    case S::font_open_file: return font_.open_file(c.rdi, c.rsi, c.r8);
    case S::font_open_memory: return font_.open_memory(c.rdi, c.rsi, uint32_t(c.rdx), c.r8);
    case S::font_open_instance: return font_.open_instance(c.rdi, c.rsi, c.rdx);
    case S::font_close: return font_.close(c.rdi);
    case S::font_get_library: return font_.get_library(c.rdi, c.rsi);
    case S::font_set_scale_pixel: case S::font_set_scale_point:
    case S::font_render_scale_pixel: case S::font_render_scale_point:
        return font_.set_scale(c.rdi, c.xmm[0], c.xmm[1], service == S::font_set_scale_point || service == S::font_render_scale_point,
                               service == S::font_render_scale_pixel || service == S::font_render_scale_point);
    case S::font_get_scale_pixel: case S::font_get_scale_point:
    case S::font_get_render_scale_pixel: case S::font_get_render_scale_point:
        return font_.get_scale(c.rdi, c.rsi, c.rdx, service == S::font_get_scale_point || service == S::font_get_render_scale_point,
                               service == S::font_get_render_scale_pixel || service == S::font_get_render_scale_point);
    case S::font_set_dpi: return font_.set_dpi(c.rdi, uint32_t(c.rsi), uint32_t(c.rdx));
    case S::font_set_slant: case S::font_render_slant: return font_.set_slant(c.rdi, c.xmm[0], service == S::font_render_slant);
    case S::font_get_slant: case S::font_get_render_slant: return font_.get_slant(c.rdi, c.rsi, service == S::font_get_render_slant);
    case S::font_set_weight: case S::font_render_weight:
        return font_.set_weight(c.rdi, c.xmm[0], c.xmm[1], uint32_t(c.rsi), service == S::font_render_weight);
    case S::font_get_weight: case S::font_get_render_weight:
        return font_.get_weight(c.rdi, c.rsi, c.rdx, c.rcx, service == S::font_get_render_weight);
    case S::font_bind: return font_.bind(c.rdi, c.rsi);
    case S::font_unbind: return font_.unbind(c.rdi);
    case S::font_call: return font_.font_call(c.rdi);
    case S::font_horizontal_layout: case S::font_vertical_layout:
        return font_.layout(c.rdi, c.rsi, service == S::font_vertical_layout);
    case S::font_glyph_metrics: case S::font_render_glyph_metrics:
        return font_.glyph_metrics(c.rdi, uint32_t(c.rsi), c.rdx, service == S::font_render_glyph_metrics);
    case S::font_kerning: return font_.kerning(c.rdi, c.rcx);
    case S::font_surface_init:
        font_.surface_init(c.rdi, c.rsi, int32_t(c.rdx), int32_t(c.rcx), int32_t(c.r8), int32_t(c.r9));
        return 0;
    case S::font_surface_scissor:
        font_.surface_scissor(c.rdi, int32_t(c.rsi), int32_t(c.rdx), int32_t(c.rcx), int32_t(c.r8));
        return 0;
    case S::font_surface_style: return font_.surface_style(c.rdi, c.rsi);
    case S::font_render_glyph: return font_.render(c.rdi, uint32_t(c.rsi), c.rdx, c.xmm[0], c.xmm[1], c.rcx, c.r8);
    case S::font_style_init: return font_.style_init(c.rdi);
    case S::font_style_scale_pixel: case S::font_style_scale_point:
        return font_.style_scale(c.rdi, c.xmm[0], c.xmm[1], service == S::font_style_scale_point);
    case S::font_style_unset_scale: return font_.style_unset(c.rdi, 1);
    case S::font_style_unset_slant: return font_.style_unset(c.rdi, 2);
    case S::font_style_unset_weight: return font_.style_unset(c.rdi, 4);
    case S::font_style_dpi: return font_.style_dpi(c.rdi, uint32_t(c.rsi), uint32_t(c.rdx));
    case S::font_style_slant: return font_.style_slant(c.rdi, c.xmm[0]);
    case S::font_style_weight: return font_.style_weight(c.rdi, c.xmm[0], c.xmm[1], uint32_t(c.rsi));
    case S::font_style_get_scale_pixel: return font_.style_get_scale(c.rdi, c.rsi, c.rdx);
    // sceAudio3dGetSpeakerArrayMemorySize(speakers, is 3D): shadPS4's sizes.
    case S::audio3d_speaker_size: return int64_t(32 + uint64_t(uint32_t(c.rdi)) * ((c.rsi & 0xff) ? 64 : 32));
    // CreateSpeakerArray(Handle*, {positions*, u32 count (1-16), bool 3D,
    // buffer*, size}*), DeleteSpeakerArray(handle).
    case S::audio3d_speaker_create: {
        uint8_t parameters[32]{};
        if (!c.rdi || !c.rsi || !memory_.read(c.rsi, parameters, sizeof parameters)) return signed32(0x80EA0004U);
        const uint32_t speakers = uint32_t(get_le(parameters + 8, 4));
        if (!get_le(parameters, 8) || !speakers || speakers > 16) return signed32(0x80EA0004U);
        std::lock_guard<std::mutex> guard(speaker_arrays_lock_);
        const uint64_t handle = 0x5350000000ull + ++speaker_array_next_;
        if (!write(c.rdi, handle, 8)) return signed32(0x80EA0004U);
        speaker_arrays_[handle] = speakers;
        return 0;
    }
    case S::audio3d_speaker_delete: {
        std::lock_guard<std::mutex> guard(speaker_arrays_lock_);
        return speaker_arrays_.erase(c.rdi) ? 0 : signed32(0x80EA0004U);
    }
    // GetSpeakerArrayMixCoefficients(handle, position (XMM0-1), spread (XMM2),
    // float* out, count = the array's speakers): 1/sqrt(count) each.
    case S::audio3d_speaker_mix: {
        uint32_t speakers = 0;
        {
            std::lock_guard<std::mutex> guard(speaker_arrays_lock_);
            const auto found = speaker_arrays_.find(c.rdi);
            if (found != speaker_arrays_.end()) speakers = found->second;
        }
        if (!c.rsi || !speakers || uint32_t(c.rdx) != speakers) return signed32(0x80EA0004U);
        const float gain = 1.f / std::sqrt(float(speakers));
        uint8_t out[16 * 4]{};
        for (uint32_t k = 0; k < speakers; ++k) std::memcpy(out + 4 * k, &gain, 4);
        return memory_.write(c.rsi, out, 4 * size_t(speakers)) ? 0 : signed32(0x80EA0004U);
    }
    case S::gnm_debug_failure: return signed32(0x8EEE00FFU);
    case S::http_uri_parse: case S::http_uri_build: case S::http_uri_copy: case S::http_uri_merge:
    case S::http_uri_escape: case S::http_uri_unescape: case S::http_uri_sweep: case S::http_parse_status:
    case S::http_parse_header:
        return http(service, c);
    case S::ime_param_init: {
        if (!c.rdi) return 0;
        uint8_t param[96]{};
        put_le(param, 0, 0xffffffffu, 4);
        return memory_.write(c.rdi, param, sizeof param) ? 0 : kernel_error(fault);
    }
    // pthread_mutexattr_getkind_np(attr): the attribute object itself (not a
    // pointer to it), its type returned.
    case S::mutexattr_kind: {
        uint32_t type = 0;
        const Error e = threads_.mutexattr_kind(c.rdi, type);
        return e ? kernel_error(e) : int64_t(type);
    }
    // sceKernelUuidCreate(SceKernelUuid*): a random version 4 UUID.
    case S::uuid_create: {
        if (!c.rdi) return kernel_error(inval);
        std::random_device device;
        uint8_t uuid[16];
        for (auto& byte : uuid) byte = uint8_t(device());
        uuid[6] = uint8_t((uuid[6] & 0x0f) | 0x40); uuid[8] = uint8_t((uuid[8] & 0x3f) | 0x80);
        return memory_.write(c.rdi, uuid, sizeof(uuid)) ? 0 : kernel_error(fault);
    }
    // inet_pton(af, const char*, void*) and inet_ntop(af, const void*, char*,
    // size): IPv4 (AF_INET, 2) only, so 0/null for anything else.
    case S::net_pton: {
        if (c.rdi != 2) return 0;
        char text[16] = {};
        for (size_t i = 0; i < sizeof(text); ++i) {
            if (!memory_.read(c.rsi + i, &text[i], 1)) return kernel_error(fault);
            if (!text[i]) break;
        }
        if (text[sizeof(text) - 1]) return 0;
        unsigned part[4]; char end = 0;
        if (std::sscanf(text, "%u.%u.%u.%u%c", &part[0], &part[1], &part[2], &part[3], &end) != 4) return 0;
        uint8_t address[4];
        for (int i = 0; i < 4; ++i) { if (part[i] > 255) return 0; address[i] = uint8_t(part[i]); }
        return memory_.write(c.rdx, address, sizeof(address)) ? 1 : kernel_error(fault);
    }
    case S::net_ntop: {
        uint8_t address[4];
        if (c.rdi != 2 || !memory_.read(c.rsi, address, sizeof(address))) return 0;
        char text[16];
        const int length = std::snprintf(text, sizeof(text), "%u.%u.%u.%u", address[0], address[1], address[2], address[3]);
        if (uint64_t(length) >= c.rcx || !memory_.write(c.rdx, text, size_t(length) + 1)) return 0;
        return int64_t(c.rdx);
    }
    case S::thread_id: return threads_.known(thread) ? int64_t(uint32_t(thread)) : kernel_error(inval);
    // FIFO/round-robin priorities: 256 lowest to 767 highest.
    case S::sched_priority_max: case S::sched_priority_min:
        if (c.rdi != 1 && c.rdi != 3) return kernel_error(inval);
        return service == S::sched_priority_max ? 767 : 256;
    // pthread_getschedparam(thread, s32* policy, sched_param*): FIFO, default priority.
    case S::sched_param_get:
        return (!c.rsi || write(c.rsi, 1, 4)) && (!c.rdx || write(c.rdx, 700, 4)) ? 0 : kernel_error(fault);
    case S::net_unavailable: return kernel_error(notsup);
    // libSceNet epoll. No socket ever opens, so a wait has nothing to report:
    // it sleeps the time asked (a negative one: until EpollAbort or the run
    // stops) instead of returning at once to a thread that would spin on it.
    // Errors are libSceNet's: 0x80410100 | errno.
    case S::net_epoll_create: {
        if (c.rsi) return signed32(0x80410116U); // EINVAL: no flag exists
        std::lock_guard<std::mutex> guard(epoll_lock_);
        if (epolls_.size() >= 256) return signed32(0x80410118U); // EMFILE
        int32_t id;
        do id = 0x4000 + (next_epoll_++ & 0x3fff); while (epolls_.count(id));
        epolls_[id] = false;
        return id;
    }
    case S::net_epoll_control: case S::net_epoll_destroy: case S::net_epoll_abort: {
        std::lock_guard<std::mutex> guard(epoll_lock_);
        auto found = epolls_.find(signed32(c.rdi));
        if (found == epolls_.end()) return signed32(0x80410109U); // EBADF
        if (service == S::net_epoll_destroy) epolls_.erase(found);
        else if (service == S::net_epoll_abort) found->second = true;
        return 0;
    }
    // EpollWait(id, events*, count, timeout in microseconds): 0 events, or EINTR once aborted.
    case S::net_epoll_wait: {
        const int32_t id = signed32(c.rdi), timeout = signed32(c.rcx);
        uint64_t left = timeout < 0 ? UINT64_MAX : uint64_t(timeout);
        for (bool first = true;; first = false) {
            {
                std::lock_guard<std::mutex> guard(epoll_lock_);
                auto found = epolls_.find(id);
                if (found == epolls_.end()) return signed32(0x80410109U); // EBADF
                if (first && (!c.rsi || signed32(c.rdx) <= 0)) return signed32(0x80410116U); // EINVAL
                if (found->second) { found->second = false; return signed32(0x80410104U); } // EINTR
            }
            if (!left) return 0;
            const uint64_t step = std::min<uint64_t>(left, 100000);
            if (threads_.sleep(step) != ok) return signed32(0x80410104U);
            if (left != UINT64_MAX) left -= step;
        }
    }
    // No PRT aperture is set: index, void** address, size_t* size.
    case S::prt_aperture: return (!c.rsi || write(c.rsi, 0, 8)) && (!c.rdx || write(c.rdx, 0, 8)) ? 0 : kernel_error(fault);
    // DiscMap: the game files are all installed, so there is no disc bitmap;
    // Func_7C98(path, offset, size, s32* flags, s32*, s32*) clears all three.
    case S::discmap_no_bitmap: return signed32(0x81100004U);
    case S::discmap_flags:
        return (!c.rcx || write(c.rcx, 0, 4)) && (!c.r8 || write(c.r8, 0, 4)) && (!c.r9 || write(c.r9, 0, 4)) ? 0 : kernel_error(fault);
    // GetDeviceCapabilityInfo(handle, info*): u64 capability, none (no HDR or VR).
    case S::video_capability: return write(c.rsi, 0, 8) ? 0 : kernel_error(fault);
    // SetGsRingSizes(esgs, gsvs): 1 MiB multiples in [4, 8] MiB each. Ring sizes
    // do not matter to the emulated GPU.
    case S::gnm_gs_rings: {
        auto valid = [](uint64_t size) { return size >= 0x400000 && size <= 0x800000 && !(size & 0xfffff); };
        return valid(uint32_t(c.rdi)) && valid(uint32_t(c.rsi)) ? 0 : 0x08000000;
    }
    case S::pad_open: return pad_.open(signed32(c.rdi), signed32(c.rsi), signed32(c.rdx), c.rcx);
    case S::pad_open_ext: return pad_.open(signed32(c.rdi), signed32(c.rsi), signed32(c.rdx), 0); // OpenExt's parameter: a different structure
    case S::pad_close: return pad_.close(signed32(c.rdi));
    case S::pad_handle: return pad_.get_handle(signed32(c.rdi), signed32(c.rsi), signed32(c.rdx));
    case S::pad_read: return pad_.read(signed32(c.rdi), c.rsi, signed32(c.rdx), false);
    case S::pad_read_state: return pad_.read(signed32(c.rdi), c.rsi, 1, true);
    case S::pad_information: return pad_.information(signed32(c.rdi), c.rsi);
    case S::pad_class_information: return pad_.class_information(signed32(c.rdi), c.rsi);
    case S::pad_ext_information: return pad_.ext_information(signed32(c.rdi), c.rsi);
    case S::pad_info: return pad_.info(c.rdi);
    // sceNgs2SystemGetUserData(system, uintptr_t*): none set (SetUserData keeps nothing).
    case S::ngs2_user_data:
        if (!c.rdi) return signed32(0x804A0230U);
        return !c.rsi || write(c.rsi, 0, 8) ? 0 : signed32(0x804A0230U);
    // RemoteplayGetConnectionStatus(user, s32* status): no Remote Play session (0, disconnected).
    case S::remoteplay_status: if (c.rsi) write(c.rsi, 0, 4); return 0;
    case S::audio_init: return audio_.initialize();
    case S::audio_open:
        return audio_.open(signed32(c.rdi), signed32(c.rsi), signed32(c.rdx), uint32_t(c.rcx), uint32_t(c.r8), uint32_t(c.r9));
    case S::audio_close: return audio_.close(signed32(c.rdi));
    case S::audio_output: return audio_.output(signed32(c.rdi), c.rsi);
    // GetLastOutputTime(handle, u64*): the process time (microseconds, as
    // sceKernelGetProcessTime) at which the last buffer began to play; 0 before any.
    case S::audio_last_time: {
        int64_t age = 0;
        bool played = false;
        if (const int64_t e = audio_.last_output(signed32(c.rdi), age, played)) return e;
        if (!c.rsi) return signed32(0x80260004U); // invalid pointer
        const uint64_t now = monotonic_us(), process = now >= started_us_ ? now - started_us_ : 0;
        const uint64_t at = !played ? 0 : age >= 0 ? (uint64_t(age) < process ? process - uint64_t(age) : 0) : process + uint64_t(-age);
        return write(c.rsi, at, 8) ? 0 : signed32(0x80260004U);
    }
    // sceMouseOpen(user, type 0, index 0 or 1, {u8 flags (1 merged), ...}*): the
    // handle is the index, as shadPS4 gives it.
    case S::mouse_open: {
        const uint32_t index = uint32_t(c.rdx);
        if (signed32(c.rdi) < 0 || signed32(c.rsi) != 0 || index > 1) return int32_t(0x80DF0001U); // invalid argument
        uint8_t flags = 0;
        if (c.rcx && !memory_.read(c.rcx, &flags, 1)) return int32_t(0x80DF0001U);
        const uint32_t bit = 1u << index;
        if ((flags & 1) && index != 0) return int32_t(0x80DF0004U); // merged: index 0 only
        if (mice_open_.fetch_or(bit) & bit) return int32_t(0x80DF0004U); // already opened
        return int64_t(index);
    }
    // sceMouseRead(handle, data*, count 1..64): one entry, no mouse connected
    // ({u64 time, bool connected, u32 buttons, s32 x, y, wheel, tilt, u8[8]}).
    case S::mouse_read: case S::mouse_close: {
        const int32_t handle = signed32(c.rdi);
        if (service == S::mouse_read && (!c.rsi || signed32(c.rdx) < 1 || signed32(c.rdx) > 64)) return int32_t(0x80DF0001U);
        if (handle < 0 || handle > 1 || !(mice_open_.load() & (1u << handle))) return int32_t(0x80DF0003U); // invalid handle
        if (service == S::mouse_close) { mice_open_.fetch_and(~(1u << handle)); return 0; }
        uint8_t data[40]{};
        const uint64_t now = monotonic_us();
        put_le(data, 0, now >= started_us_ ? now - started_us_ : 0, 8);
        return memory_.write(c.rsi, data, sizeof(data)) ? 1 : int32_t(0x80DF0001U);
    }
    // sceKeyboardOpen: handle 1; ReadState(1, {s64 time, u8[8], u32 1, u32 keys, locks,
    // modifiers, u16 codes[32]}*): no key down.
    case S::keyboard_open: return 1;
    case S::answer_true: return 1;
    case S::main_soc_id: return 0x710f10;
    // GetAppInfo(pid, OrbisKernelAppInfo*): 72 bytes; a param.sfo (has_param_sfo
    // at 44), no title workaround bits.
    case S::app_info: {
        if (!c.rsi) return 0;
        uint8_t info[72] = {};
        info[44] = 1;
        return memory_.write(c.rsi, info, sizeof info) ? 0 : kernel_error(fault);
    }
    // TitleWorkaroundIsEnabled(OrbisKernelTitleWorkaround* {version, align,
    // u64 ids[2]}, bit, s32* result): the bit, below 0x3a.
    case S::title_workaround: {
        if (!c.rdi || !c.rdx) return kernel_error(fault);
        const int32_t bit = signed32(c.rsi);
        if (bit < 0 || bit >= 0x3a) return kernel_error(inval);
        uint8_t ids[8];
        if (!memory_.read(c.rdi + 8, ids, sizeof ids)) return kernel_error(fault);
        return write(c.rdx, (get_le(ids, 8) >> bit) & 1, 4) ? 0 : kernel_error(fault);
    }
    // MemoryPoolGetBlockStats(stats*, size): four zero block counts (the pools are not used).
    case S::pool_block_stats: {
        if (!c.rdi || !c.rsi) return 0;
        const uint8_t zeros[16] = {};
        return memory_.write(c.rdi, zeros, std::min<uint64_t>(c.rsi, sizeof zeros)) ? 0 : kernel_error(fault);
    }
    // DebugOutText(unknown, text): debug output, as the game's standard output.
    case S::debug_text: {
        char text[1024];
        if (!c.rsi || !memory_.read_cstring(c.rsi, text, sizeof text)) return 0;
        const size_t length = std::strlen(text);
        std::fwrite(text, 1, length, stderr);
        std::lock_guard<std::mutex> guard(lock_);
        console_.insert(console_.end(), text, text + length);
        if (console_.size() > console_limit) console_.erase(console_.begin(), console_.end() - std::ptrdiff_t(console_limit));
        return 0;
    }
    // Pool statistics: nothing allocated (the pools are not used).
    case S::pool_stats:
        if (!c.rsi) return 0;
        for (uint64_t at = 0; at < 32; at += 8) if (!write(c.rsi + at, 0, 8)) return kernel_error(fault);
        return 0;
    // SslGetCaCerts(context, {SslData* certificates, size_t count, void* pool}*).
    case S::ssl_ca_certs:
        if (!c.rsi) return kernel_error(inval);
        for (uint64_t at = 0; at < 24; at += 8) if (!write(c.rsi + at, 0, 8)) return kernel_error(fault);
        return 0;
    case S::np_party_members: return int32_t(0x80552506U); // not in a party
    case S::np_party_state: return !c.rdi || write(c.rdi, 2, 2) ? 0 : int32_t(0x80552506U); // NotInParty
    case S::mutex_isowned: return threads_.mutex_owned(c.rdi, thread) ? 1 : 0;
    // GetUserColor(user, color*): players 1 to 4 blue, red, green, pink.
    case S::user_color:
        if (!c.rsi) return int32_t(0x80960005U); // invalid argument
        return write(c.rsi, uint32_t(signed32(c.rdi) - 1) & 3, 4) ? 0 : int32_t(0x80960005U);
    case S::keyboard_read: {
        if (signed32(c.rdi) != 1) return int32_t(0x80DA0003U); // invalid handle
        uint8_t data[96]{};
        const uint64_t now = monotonic_us();
        put_le(data, 0, now >= started_us_ ? now - started_us_ : 0, 8);
        put_le(data, 16, 1, 4);
        return c.rsi && memory_.write(c.rsi, data, sizeof(data)) ? 0 : int32_t(0x80DA0001U);
    }
    // GetSystemState({float loudness, u8[4], u64[3]}*): all zero, as shadPS4.
    case S::audio_system_state:
        if (!c.rdi) return signed32(0x80260004U);
        for (uint64_t at = 0; at < 32; at += 8) if (!write(c.rdi + at, 0, 8)) return signed32(0x80260004U);
        return 0;
    case S::user_terminate: return user_service_.terminate();
    case S::user_initial: return user_service_.initial_user(c.rdi);
    // Local multiplayer: users 2..4 exist once their controller was reported.
    case S::user_login_list: return user_service_.login_users(c.rdi, pad_.logged_in_users());
    case S::user_event: return user_service_.event(c.rdi, pad_.logged_in_users());
    case S::user_name: return user_service_.user_name(signed32(c.rdi), c.rsi, c.rdx, pad_.logged_in_users());
    case S::video_open: return videoout_.open(signed32(c.rsi), signed32(c.rdx), c.rcx);
    case S::video_close: return videoout_.close(c.rdi);
    case S::video_attribute: {
        uint8_t pitch[8];
        if (!c.rsp || c.rsp > UINT64_MAX - 8 || !memory_.read(c.rsp + 8, pitch, 8)) return PS4VideoOut::error(2);
        return videoout_.set_attribute(c.rdi, uint32_t(c.rsi), uint32_t(c.rdx), uint32_t(c.rcx), uint32_t(c.r8), uint32_t(c.r9), uint32_t(get_le(pitch, 8)));
    }
    case S::video_change_attribute: return videoout_.change_attribute(c.rdi, signed32(c.rsi), c.rdx);
    case S::video_register: {
        const int64_t result = videoout_.register_buffers(c.rdi, signed32(c.rsi), c.rdx, signed32(c.rcx), c.r8);
        // A refused buffer address (0x80290013): which one and how much of it
        // is mapped readable, in the stop report (games quit on this error).
        if (result == int32_t(0x80290013)) {
            auto hex = [](uint64_t value) { char text[20]; std::snprintf(text, sizeof text, "%llx", (unsigned long long)value); return std::string(text); };
            uint8_t attribute[24] = {};
            (void)memory_.read(c.r8, attribute, sizeof(attribute));
            const uint64_t pitch = get_le(attribute + 20, 4), height = get_le(attribute + 16, 4), bytes = pitch * height * 4;
            std::string line = "[MaxPS4] sceVideoOutRegisterBuffers refusé : format 0x" + hex(get_le(attribute, 4)) +
                " tiling " + std::to_string(get_le(attribute + 4, 4)) + " " + std::to_string(get_le(attribute + 12, 4)) + "x" +
                std::to_string(height) + " pitch " + std::to_string(pitch) + " (" + std::to_string(bytes >> 10) + " Kio)";
            for (int32_t i = 0; i < signed32(c.rcx) && i < 16; ++i) {
                uint8_t wire[8] = {};
                const uint64_t address = memory_.read(c.rdx + uint64_t(i) * 8, wire, 8) ? get_le(wire, 8) : 0;
                const size_t readable = address ? std::max(memory_.contiguous(address, size_t(bytes), 4),
                                                           dynamic_ ? dynamic_->contiguous(address, size_t(bytes), 4) : 0) : 0;
                line += " · image " + std::to_string(i) + " 0x" + hex(address) + " lisible " + std::to_string(readable >> 10) + " Kio";
            }
            line += "\n";
            std::lock_guard<std::mutex> guard(lock_);
            for (const auto& entry : batch_log_) line += "[MaxPS4]   BatchMap " + entry + "\n";
            console_.insert(console_.end(), line.begin(), line.end());
            if (console_.size() > console_limit) console_.erase(console_.begin(), console_.end() - std::ptrdiff_t(console_limit));
        }
        return result;
    }
    case S::video_unregister: return videoout_.unregister_buffers(c.rdi, signed32(c.rsi));
    case S::video_submit: videoout_.pace(); return videoout_.submit(c.rdi, signed32(c.rsi), signed32(c.rdx), c.rcx);
    case S::video_pending: return videoout_.pending(c.rdi);
    case S::video_resolution: return videoout_.resolution(c.rdi, c.rsi);
    case S::video_flip_rate: return videoout_.set_flip_rate(c.rdi, signed32(c.rsi));
    case S::sema_create: return kernel_error(threads_.sema_create(c.rdi, c.rsi, signed32(c.rcx), signed32(c.r8)));
    case S::sema_delete: return kernel_error(threads_.sema_delete(c.rdi));
    case S::sema_wait: case S::sema_poll:
        return kernel_error(threads_.sema_wait(c.rdi, signed32(c.rsi), service == S::sema_wait ? c.rdx : 0, service == S::sema_poll));
    case S::sema_signal: return kernel_error(threads_.sema_signal(c.rdi, signed32(c.rsi)));
    case S::sema_cancel: return kernel_error(threads_.sema_cancel(c.rdi, signed32(c.rsi), c.rdx));
    case S::flag_create: return kernel_error(threads_.flag_create(c.rdi, c.rsi, uint32_t(c.rdx), c.rcx));
    case S::flag_delete: return kernel_error(threads_.flag_delete(c.rdi));
    case S::flag_set: case S::flag_clear: return kernel_error(threads_.flag_set(c.rdi, c.rsi, service == S::flag_clear, thread));
    case S::flag_wait: case S::flag_poll:
        return kernel_error(threads_.flag_wait(c.rdi, c.rsi, uint32_t(c.rdx), c.rcx,
                                               service == S::flag_wait ? c.r8 : 0, service == S::flag_poll, thread));
    case S::flag_cancel: return kernel_error(threads_.flag_cancel(c.rdi, c.rsi, c.rdx));
    case S::process_counter: {
        timespec t{};
        if (::clock_gettime(CLOCK_MONOTONIC, &t) != 0) return 0;
        const uint64_t now = uint64_t(t.tv_sec) * 1000000000ULL + uint64_t(t.tv_nsec);
        return int64_t(now - std::min(now, started_us_ * 1000));
    }
    case S::counter_frequency: return 1000000000;
    case S::kernel_sleep: return kernel_error(threads_.sleep(uint64_t(uint32_t(c.rdi)) * 1000000));
    // sysconf(name), FreeBSD numbering: the values a PS4 game asks for, others invalid.
    case S::sysconf:
        switch (signed32(c.rdi)) {
        case 1: return 262144;   // ARG_MAX
        case 3: return 128;      // CLK_TCK
        case 4: return 1023;     // NGROUPS_MAX
        case 5: return 1024;     // OPEN_MAX
        case 47: return 16384;   // PAGESIZE
        case 57: return 8;       // NPROCESSORS_CONF
        case 58: return 7;       // NPROCESSORS_ONLN: the cores a game runs on
        default: return kernel_error(inval);
        }
    case S::np_state: return c.rsi && write(c.rsi, 1, 4) ? 0 : signed32(0x80550003U); // 1: signed out.
    case S::np_signed_out: return signed32(0x80550006U);
    case S::camera_not_connected: return signed32(0x802E0010U);
    case S::move_open: return 0x30b0100;
    case S::hmd_disconnected: return signed32(0x81110004U);
    // OrbisHmdDeviceInformation (32 bytes): status NOT_DETECTED (2), the rest 0.
    case S::hmd_device_info: {
        if (!c.rdi) return signed32(0x81110008U);
        uint8_t info[32]{};
        info[0] = 2;
        return memory_.write(c.rdi, info, sizeof info) ? 0 : signed32(0x81110008U);
    }
    case S::save_transfer_mount: return c.rdi && c.rsi ? signed32(0x809F0008U) : signed32(0x809F0000U);
    case S::entitlement_key: return c.rsi && c.rdx ? signed32(0x80D90007U) : signed32(0x80D90002U);
    case S::np_create_request: return next_np_request_++;
    // sceAppContentInitialize(initParam, bootParam*): bootParam.attr 0 (normal boot).
    case S::app_init: return !c.rsi || write(c.rsi, 0, 4) ? 0 : signed32(0x80D90002U);
    case S::module_load_start: case S::module_dlsym: case S::module_list: case S::module_info_unwind:
    case S::module_info: case S::module_info_ex:
        return module_service(service, c);
    case S::app_addcont_list: return addcont_list(c.rsi, uint32_t(c.rdx), c.rcx);
    case S::app_addcont_info: return addcont_info(c.rsi, c.rdx);
    case S::app_addcont_mount: return addcont_mount(c.rsi, c.rdx);
    case S::app_addcont_unmount: return addcont_unmount(c.rdi);
    // AppParamGetInt(paramId, value*): SKU flag (0) 3 = full game, user params 0.
    case S::app_param_int:
        if (c.rdi > 4 || !c.rsi) return signed32(0x80D90002U);
        return write(c.rsi, c.rdi == 0 ? 3 : 0, 4) ? 0 : signed32(0x80D90002U);
    case S::app_temp_mount: return temp_mount(c.rsi);
    case S::app_temp_mount1: return temp_mount(c.rdi); // TemporaryDataMount(mountPoint*), before Mount2's option
    case S::rtc_current_tick: case S::rtc_current_clock: case S::rtc_current_local:
    case S::rtc_get_tick: case S::rtc_set_tick: case S::rtc_resolution: case S::rtc_utc_to_local: case S::rtc_time_t:
    case S::rtc_add_micro: case S::rtc_add_seconds: case S::rtc_add_minutes: case S::rtc_add_hours:
    case S::rtc_add_days: case S::rtc_add_weeks: case S::rtc_add_months: case S::rtc_add_years:
    case S::rtc_compare: case S::rtc_check_valid: case S::rtc_day_of_week: case S::rtc_days_in_month:
    case S::rtc_leap_year: case S::rtc_local_to_utc: case S::rtc_set_time_t: case S::rtc_get_filetime:
    case S::rtc_set_filetime: case S::rtc_format_3339: case S::rtc_format_3339_local: case S::rtc_format_2822:
    case S::rtc_format_2822_local: case S::rtc_get_dos: case S::rtc_set_dos: case S::rtc_parse_3339: case S::rtc_parse_any:
        return rtc(service, c);
    // GetGameInfo(context, handle, details*, data*), GetGroupInfo and
    // GetTrophyInfo(context, handle, id, details*, data*): each structure
    // starts with its size (u64); everything after it is zeroed.
    case S::trophy_game_info: case S::trophy_group_info: {
        auto zero_sized = [&](uint64_t address) {
            uint8_t wire[8];
            if (!address) return true;
            if (!memory_.read(address, wire, 8)) return false;
            const uint64_t size = std::min<uint64_t>(get_le(wire, 8), 4096);
            if (size <= 8) return true;
            const std::vector<uint8_t> zeros(size_t(size - 8), 0);
            return memory_.write(address + 8, zeros.data(), zeros.size());
        };
        const bool game = service == S::trophy_game_info;
        return zero_sized(game ? c.rdx : c.rcx) && zero_sized(game ? c.rcx : c.r8) ? 0 : signed32(0x80551604U);
    }
    // Get{Game,Group,Trophy}Icon(context, handle, [id,] buffer, u64* size): ICON_FILE_NOT_FOUND.
    case S::trophy_no_icon: return signed32(0x80551614U);
    // GetTrophyUnlockState(context, handle, flag array* (128 bits), u32* count).
    case S::trophy_unlock_state: {
        const uint8_t none[16] = {};
        return (!c.rdx || memory_.write(c.rdx, none, sizeof(none))) && (!c.rcx || write(c.rcx, 0, 4)) ? 0 : signed32(0x80551604U);
    }
    // GetDisplaySafeAreaInfo(info*): float ratio 1.0 (the whole screen).
    case S::safe_area: return c.rdi && write(c.rdi, 0x3f800000, 4) ? 0 : signed32(0x80A10003U);
    case S::trophy_create_context: case S::trophy_create_handle:
        return c.rdi && write(c.rdi, 1, 4) ? 0 : signed32(0x80551604U);
    // UnlockTrophy(context, handle, trophyId, platinumId*): no platinum unlocked.
    case S::trophy_unlock: return !c.rcx || write(c.rcx, uint32_t(-1), 4) ? 0 : signed32(0x80551604U);
    case S::save_init: return 0;
    case S::save_mount1: case S::save_umount2: case S::save_search: case S::save_set_param: case S::save_get_param:
    case S::save_save_icon: case S::save_load_icon: case S::save_delete: case S::save_mount_info: case S::save_event: case S::save_no_backup:
    case S::save_progress: case S::save_memory_setup: case S::save_memory_get: case S::save_memory_set:
    case S::save_memory_setup2: case S::save_memory_get2: case S::save_memory_set2:
        return save_service(service, c);
    // libSceAjm (MP3 and AT9, maxps4_ps4_ajm.h). The Ra job helpers take their last
    // arguments on the stack (7th at RSP+8) and return the batch's new end.
    case S::ajm_initialize: return ajm_.initialize(c.rsi);
    case S::ajm_finalize: ajm_.reset(); return 0;
    case S::ajm_module_register: case S::ajm_module_unregister: return 0;
    case S::ajm_instance_create: return ajm_.instance_create(uint32_t(c.rsi), c.rdx, c.rcx);
    case S::ajm_instance_destroy: return ajm_.instance_destroy(uint32_t(c.rsi));
    case S::ajm_job_control: case S::ajm_job_run: {
        uint64_t stack[4] = {};
        const size_t words = service == S::ajm_job_run ? 4 : 2;
        if (!c.rsp || !memory_.read(c.rsp + 8, stack, words * 8)) return 0;
        if (service == S::ajm_job_control)
            return int64_t(ajm_.job_control(c.rdi, uint32_t(c.rsi), c.rdx, c.rcx, c.r8, c.r9, stack[0]));
        return int64_t(ajm_.job_run(c.rdi, uint32_t(c.rsi), c.rdx, c.rcx, c.r8, c.r9, stack[0], stack[1], stack[2]));
    }
    // RunSplitBufferRa(batch, instance, flags, AjmBuffer* inputs, count, AjmBuffer*
    // outputs, then on the stack: count, sideband, sideband size, return address).
    case S::ajm_job_split: {
        uint64_t stack[3] = {};
        if (!c.rsp || !memory_.read(c.rsp + 8, stack, sizeof stack)) return 0;
        return int64_t(ajm_.job_run_split(c.rdi, uint32_t(c.rsi), c.rdx, c.rcx, c.r8, c.r9, stack[0], stack[1], stack[2]));
    }
    case S::ajm_job_inline: return int64_t(ajm_.job_inline(c.rdi, c.rsi, c.rdx, c.rcx));
    case S::ajm_mp3_parse: return ajm_.parse_mp3_frame(c.rdi, uint32_t(c.rsi), signed32(c.rdx), c.rcx);
    // InstanceCodecType(instance): the codec in an instance id's bits 14-18.
    case S::ajm_codec_type: return int64_t((c.rdi >> 14) & 0x1f);
    case S::ajm_batch_start: return ajm_.batch_start(c.rsi, c.rdx, c.r9);
    // libSceAudio3d (maxps4_ps4_audio3d.h).
    // libSceFiber (maxps4_ps4_fiber.h). _sceFiberInitializeImpl(fiber, name,
    // entry, argOnInitialize, addrContext, sizeContext, optParam, buildVersion)
    // and the internal-option form (optParam, flags, buildVersion): seventh
    // and later on the stack, past the return address.
    case S::fiber_initialize:
    case S::fiber_initialize_option: {
        uint64_t stack[2] = {};
        if (!c.rsp || c.rsp > UINT64_MAX - 24 || !memory_.read(c.rsp + 8, stack, sizeof stack)) return PS4Fibers::error_null;
        const uint32_t flags = service == S::fiber_initialize_option ? uint32_t(stack[1]) : 0u;
        return fibers_.initialize(c.rdi, c.rsi, c.rdx, c.rcx, c.r8, c.r9, stack[0], flags);
    }
    case S::fiber_option_initialize: return fibers_.option_initialize(c.rdi);
    case S::fiber_finalize: return fibers_.finalize(c.rdi);
    case S::fiber_get_info: return fibers_.get_info(c.rdi, c.rsi);
    case S::fiber_rename: return fibers_.rename(c.rdi, c.rsi);
    case S::fiber_size_check_start: return fibers_.start_size_check(uint32_t(c.rdi));
    case S::fiber_size_check_stop: return fibers_.stop_size_check();
    case S::fiber_get_self: return fibers_.get_self(thread, c.rdi);
    case S::fiber_frame_pointer: return fibers_.frame_pointer(thread, c.rdi);
    // Context switches need the caller's registers: only through fiber().
    case S::fiber_run: case S::fiber_attach_run: case S::fiber_switch: case S::fiber_attach_switch: case S::fiber_return:
        return kernel_error(nosys);
    case S::audio3d_initialize: return audio3d_.initialize(int64_t(c.rdi));
    case S::audio3d_terminate: return audio3d_.terminate();
    case S::audio3d_default_parameters: return audio3d_.default_parameters(c.rdi);
    case S::audio3d_port_open: return audio3d_.port_open(signed32(c.rdi), c.rsi, c.rdx);
    case S::audio3d_port_create: return audio3d_.port_create(uint32_t(c.rdi), uint32_t(c.rsi), int64_t(c.rdx), c.rcx);
    case S::audio3d_port_close: return audio3d_.port_close(uint32_t(c.rdi));
    case S::audio3d_object_reserve: return audio3d_.object_reserve(uint32_t(c.rdi), c.rsi);
    case S::audio3d_object_unreserve: return audio3d_.object_unreserve(uint32_t(c.rdi), uint32_t(c.rsi));
    case S::audio3d_object_attribute: return audio3d_.object_attribute(uint32_t(c.rdi), uint32_t(c.rsi), uint32_t(c.rdx), c.rcx, c.r8);
    case S::audio3d_object_attributes: return audio3d_.object_attributes(uint32_t(c.rdi), uint32_t(c.rsi), c.rdx, c.rcx);
    case S::audio3d_bed_write: return audio3d_.bed_write(uint32_t(c.rdi), uint32_t(c.rsi), uint32_t(c.rdx), c.rcx, uint32_t(c.r8), 0);
    case S::audio3d_bed_write2: return audio3d_.bed_write(uint32_t(c.rdi), uint32_t(c.rsi), uint32_t(c.rdx), c.rcx, uint32_t(c.r8), uint32_t(c.r9));
    case S::audio3d_advance: return audio3d_.advance(uint32_t(c.rdi));
    case S::audio3d_push: return audio3d_.push(uint32_t(c.rdi), uint32_t(c.rsi));
    case S::audio3d_flush: return audio3d_.flush(uint32_t(c.rdi));
    case S::audio3d_queue_level: return audio3d_.queue_level(uint32_t(c.rdi), c.rsi, c.rdx);
    case S::audio3d_attributes_supported: return audio3d_.attributes_supported(uint32_t(c.rdi), c.rsi, c.rdx);
    case S::audio3d_out_open: {
        // AudioOutOpen(port, user, type, index, length, frequency, param): param on the stack.
        uint64_t param = 0;
        if (!c.rsp || !memory_.read(c.rsp + 8, &param, 8)) return PS4Audio3d::error_invalid_parameter;
        return audio3d_.audio_out_open(uint32_t(c.rdi), signed32(c.rsi), signed32(c.rdx), signed32(c.rcx), uint32_t(c.r8), uint32_t(c.r9), uint32_t(param));
    }
    case S::audio3d_out_output: return audio3d_.audio_out_output(signed32(c.rdi), c.rsi);
    case S::audio3d_out_outputs: return audio3d_.audio_out_outputs(c.rdi, uint32_t(c.rsi));
    case S::audio3d_out_close: return audio3d_.audio_out_close(signed32(c.rdi));
    case S::ajm_batch_wait: return 0;
    case S::save_term: save_umount(0); return 0;
    case S::save_mount2: return save_mount(c.rdi, c.rsi);
    case S::save_umount: return save_umount(c.rdi);
    case S::save_dialog_init: save_dialog_status_ = 1; return 0;
    case S::save_dialog_open: save_dialog_status_ = 3; return 0;
    case S::save_dialog_update: return save_dialog_status_;
    // OrbisSaveDataDialogResult: mode@0 (kept), result@4, buttonId@8 (1 = OK/Yes).
    case S::save_dialog_result:
        if (save_dialog_status_ != 3) return signed32(0x80b80008U); // Not finished.
        return write(c.rdi + 4, 0, 4) && write(c.rdi + 8, 1, 4) ? 0 : signed32(0x80b80004U);
    case S::save_dialog_term: save_dialog_status_ = 0; return 0;
    // Dialog status: 0 none, 1 initialized, 2 running, 3 finished.
    case S::msg_init: msg_dialog_status_ = 1; return 0;
    case S::msg_open: msg_dialog_status_ = 3; return 0;
    case S::msg_status: return msg_dialog_status_;
    // OrbisMsgDialogResult: mode@0 (kept), result@4, buttonId@8 (1 = OK/Yes).
    case S::msg_result:
        if (msg_dialog_status_ != 3) return signed32(0x80B80008U);
        return c.rdi && write(c.rdi + 4, 0, 4) && write(c.rdi + 8, 1, 4) ? 0 : signed32(0x80B80004U);
    case S::msg_close: if (msg_dialog_status_) msg_dialog_status_ = 3; return 0;
    case S::msg_term: msg_dialog_status_ = 0; return 0;
    // sceImeDialogInit(OrbisImeDialogParam*, extended*): finished at once, OK,
    // with the text the game put in its input buffer (u16 at +40, its length
    // limit at +36). An empty one gets the placeholder (+64), or "Player": a
    // name left empty may only bring the keyboard back.
    case S::ime_dialog_init: {
        if (ime_dialog_status_) return signed32(0x80BC0001U);
        if (!c.rdi) return signed32(0x80BC0031U);
        uint8_t param[96];
        if (!memory_.read(c.rdi, param, sizeof param)) return signed32(0x80BC0031U);
        const uint64_t buffer = get_le(param + 40, 8), placeholder = get_le(param + 64, 8);
        const uint32_t limit = uint32_t(get_le(param + 36, 4));
        uint16_t first = 0;
        if (buffer && limit && memory_.read(buffer, &first, 2) && !first) {
            std::vector<uint16_t> text;
            for (uint16_t ch = 0; placeholder && text.size() < limit && memory_.read(placeholder + 2 * text.size(), &ch, 2) && ch;)
                text.push_back(ch);
            if (text.empty()) for (const char* p = "Player"; *p && text.size() < limit; ++p) text.push_back(uint16_t(*p));
            text.push_back(0);
            if (!memory_.write(buffer, text.data(), 2 * text.size())) return signed32(0x80BC0031U);
        }
        ime_dialog_status_ = 2; ime_dialog_end_ = 0;
        return 0;
    }
    case S::ime_dialog_status: return ime_dialog_status_;
    // OrbisImeDialogResult: endstatus@0, 12 reserved bytes.
    case S::ime_dialog_result:
        if (!ime_dialog_status_) return signed32(0x80BC0107U);
        return c.rdi && write(c.rdi, ime_dialog_end_, 4) ? 0 : signed32(0x80BC0031U);
    case S::ime_dialog_term:
        if (!ime_dialog_status_) return signed32(0x80BC0107U);
        ime_dialog_status_ = ime_dialog_end_ = 0;
        return 0;
    case S::ime_dialog_abort:
        if (!ime_dialog_status_) return signed32(0x80BC0105U);
        ime_dialog_status_ = 2; ime_dialog_end_ = 2;
        return 0;
    case S::error_init: error_dialog_status_ = 1; return 0;
    case S::error_open: error_dialog_status_ = 3; return 0;
    case S::error_status: return error_dialog_status_;
    case S::error_close: if (error_dialog_status_) error_dialog_status_ = 3; return 0;
    case S::error_term: error_dialog_status_ = 0; return 0;
    // GetState(s32*): 0, disconnected. GetInfo: not connected.
    case S::netctl_state: return c.rdi && write(c.rdi, 0, 4) ? 0 : signed32(0x80412101U);
    case S::netctl_info: return signed32(0x80412108U);
    // RegisterCallback(func, arg, s32* id): never called back.
    case S::netctl_callback: return !c.rdx || write(c.rdx, 1, 4) ? 0 : signed32(0x80412101U);
    case S::net_pool: return 1;
    case S::playgo_open: return c.rdi && write(c.rdi, 1, 4) ? 0 : signed32(0x80B20002U);
    // GetLocus(handle, u16* chunks, count, s8* loci): 3, local and fast.
    case S::playgo_locus:
        if (!c.rsi || !c.rcx || c.rdx > 0xffff) return signed32(0x80B20002U);
        for (uint64_t i = 0; i < c.rdx; ++i) if (!write(c.rcx + i, 3, 1)) return signed32(0x80B20002U);
        return 0;
    // GetProgress(handle, chunks, count, {u64 progress, total}*): complete.
    case S::playgo_progress: return c.rcx && write(c.rcx, 1, 8) && write(c.rcx + 8, 1, 8) ? 0 : signed32(0x80B20002U);
    // GetToDoList(handle, list, count, u32* entries): nothing to do.
    case S::playgo_todo: return c.rcx && write(c.rcx, 0, 4) ? 0 : signed32(0x80B20002U);
    case S::playgo_eta: return c.rcx && write(c.rcx, 0, 8) ? 0 : signed32(0x80B20002U);
    case S::playgo_speed: return c.rsi && write(c.rsi, 2, 4) ? 0 : signed32(0x80B20002U); // Full speed.
    case S::playgo_language: return c.rsi && write(c.rsi, UINT64_MAX, 8) ? 0 : signed32(0x80B20002U);
    // GetChunkId(handle, u16* list, count, u32* entries): one chunk, 0.
    case S::playgo_chunks:
        if (!c.rcx) return signed32(0x80B20002U);
        if (c.rsi && c.rdx && !write(c.rsi, 0, 2)) return signed32(0x80B20002U);
        return write(c.rcx, 1, 4) ? 0 : signed32(0x80B20002U);
    // GetRandomNumber(void* buffer, size): at most 64 bytes.
    case S::random_number: {
        if (!c.rdi || c.rsi > 64) return signed32(0x817C0016U);
        std::random_device device;
        uint8_t bytes[64];
        for (uint64_t i = 0; i < c.rsi; ++i) bytes[i] = uint8_t(device());
        return memory_.write(c.rdi, bytes, size_t(c.rsi)) ? 0 : signed32(0x817C0016U);
    }
    // GetFsSandboxRandomWord(): a const char* to 10 random letters, kept in
    // one read-only page mapped on first use.
    case S::sandbox_word: {
        std::lock_guard<std::mutex> guard(lock_);
        if (sandbox_word_) return int64_t(sandbox_word_);
        if (!dynamic_) return 0;
        uint64_t page = 0;
        if (dynamic_->place(0, PS4VirtualMemory::page_size, 0, 3, false, page) != ok) return 0;
        static const char letters[] = "abcdefghijklmnopqrstuvwxyz";
        std::random_device device;
        char word[11]{};
        for (int i = 0; i < 10; ++i) word[i] = letters[device() % 26];
        if (!memory_.write(page, word, sizeof(word))) return 0;
        (void)dynamic_->protect(page, PS4VirtualMemory::page_size, 1);
        sandbox_word_ = page;
        return int64_t(page);
    }
    // Outputs(OrbisAudioOutOutputParam* {s32 handle; u32; const void* samples}, count).
    // Outputs(OrbisAudioOutOutputParam* (handle, samples*), count): the
    // buffers in order; the frames per buffer, as shadPS4.
    case S::audio_outputs: {
        if (!c.rdi || !c.rsi || c.rsi > 25) return signed32(0x8026000AU);
        int64_t frames = 0;
        for (uint64_t i = 0; i < c.rsi; ++i) {
            uint8_t entry[16];
            if (!memory_.read(c.rdi + 16 * i, entry, sizeof(entry))) return signed32(0x80260005U);
            const int32_t handle = signed32(get_le(entry, 4));
            const int64_t result = audio_.output(handle, get_le(entry + 8, 8));
            if (result < 0) return result;
            if (i == 0) frames = audio_.frames(handle);
        }
        return frames;
    }
    // GetPortState(handle, state*): the main output, stereo, full volume.
    case S::audio_port_state: {
        uint8_t state[32]{};
        put_le(state, 0, 1, 2); state[2] = 2; put_le(state, 4, 127, 2);
        return c.rsi && memory_.write(c.rsi, state, sizeof(state)) ? 0 : signed32(0x80260005U);
    }
    case S::video_flip_status: return videoout_.flip_status(c.rdi, c.rsi);
    case S::video_vblank_status: return videoout_.vblank_status(c.rdi, c.rsi);
    case S::video_add_flip: case S::video_add_vblank:
        return videoout_.add_event(c.rdi, c.rsi, service == S::video_add_flip ? 6 : 7, c.rdx);
    case S::video_delete_flip: case S::video_delete_vblank:
        return videoout_.add_event(c.rdi, c.rsi, service == S::video_delete_flip ? 6 : 7, 0, true);
    case S::video_event_id: case S::video_event_data: case S::video_event_count:
        return videoout_.event_field(c.rdi, c.rsi, service == S::video_event_id ? 0 : service == S::video_event_data ? 1 : 2);
    case S::graphics_event_add: return kernel_error(threads_.graphics_event_add(c.rdi, c.rsi, c.rdx));
    case S::graphics_event_delete: return kernel_error(threads_.graphics_event_delete(c.rdi, c.rsi));
    case S::equeue_create: return kernel_error(threads_.equeue_create(c.rdi, c.rsi));
    case S::equeue_delete: return kernel_error(threads_.equeue_delete(c.rdi));
    case S::equeue_wait:
        return kernel_error(threads_.equeue_wait(c.rdi, c.rsi, signed32(c.rdx), c.rcx, c.r8));
    case S::user_event_add: case S::user_event_add_edge:
        return kernel_error(threads_.user_event_add(c.rdi, signed32(c.rsi), service == S::user_event_add_edge));
    case S::user_event_delete: return kernel_error(threads_.user_event_delete(c.rdi, signed32(c.rsi)));
    // kqueue(): the queue's handle is the descriptor.
    case S::posix_kqueue: {
        uint64_t handle = 0;
        const Error e = threads_.equeue_open(handle);
        return e ? kernel_error(e) : int64_t(handle);
    }
    // kevent(kq, changelist, nchanges, eventlist, nevents, timeout): each
    // change (32 bytes: u64 ident, s16 filter, u16 flags, u32 fflags, s64
    // data, u64 udata) first, as shadPS4 applies them: EVFILT_USER (-11)
    // added (EV_ADD 1, EV_CLEAR 0x20 edge), deleted (EV_DELETE 2) or
    // triggered (NOTE_TRIGGER 0x1000000, udata kept); EVFILT_TIMER (-7) added
    // every `data` ms or deleted; other filters left alone. Then up to
    // nevents events, waiting until timeout (null: no limit). The count.
    case S::posix_kevent: {
        const int64_t changes = int64_t(c.rdx), wanted = int64_t(c.r8);
        if (changes < 0 || wanted < 0 || (changes && !c.rsi)) return kernel_error(inval);
        for (int64_t k = 0; k < changes; ++k) {
            uint8_t e[32];
            if (c.rsi > UINT64_MAX - uint64_t(k) * 32 - 31 || !memory_.read(c.rsi + uint64_t(k) * 32, e, sizeof e))
                return kernel_error(fault);
            const uint64_t ident = get_le(e, 8), data = get_le(e + 16, 8), udata = get_le(e + 24, 8);
            const int16_t filter = int16_t(get_le(e + 8, 2));
            const uint32_t flags = uint32_t(get_le(e + 10, 2)), fflags = uint32_t(get_le(e + 12, 4));
            Error result = ok;
            if (filter == -11) {
                if (flags & 1) result = threads_.user_event_add(c.rdi, int32_t(ident), (flags & 0x20) != 0);
                if (result == ok && (flags & 2)) result = threads_.user_event_delete(c.rdi, int32_t(ident));
                if (result == ok && (fflags & 0x1000000)) result = threads_.user_event_trigger(c.rdi, int32_t(ident), udata);
            } else if (filter == -7) {
                if (flags & 1) result = threads_.timer_event_add(c.rdi, int32_t(ident), std::max<uint64_t>(data, 1) * 1000000, udata, false);
                if (result == ok && (flags & 2)) result = threads_.timer_event_delete(c.rdi, int32_t(ident), false);
            }
            if (result != ok) return kernel_error(result);
        }
        if (!wanted) return 0;
        int64_t micros = -1;
        if (c.r9) {
            uint8_t spec[16];
            if (!memory_.read(c.r9, spec, sizeof spec)) return kernel_error(fault);
            const int64_t seconds = int64_t(get_le(spec, 8)), nanos = int64_t(get_le(spec + 8, 8));
            if (seconds < 0 || nanos < 0 || nanos >= 1000000000) return kernel_error(inval);
            micros = std::min<int64_t>(seconds, 86400 * 365) * 1000000 + nanos / 1000;
        }
        int32_t returned = 0;
        const Error e = threads_.kevent_wait(c.rdi, c.rcx, int32_t(std::min<int64_t>(wanted, INT32_MAX)), micros, returned);
        return e ? kernel_error(e) : returned;
    }
    // AddTimerEvent(queue, id, usec, udata); AddHRTimerEvent(queue, id, const timespec*, udata).
    case S::timer_event_add: return kernel_error(threads_.timer_event_add(c.rdi, signed32(c.rsi), uint64_t(uint32_t(c.rdx)) * 1000, c.rcx, false));
    case S::hrtimer_event_add: {
        uint8_t spec[16];
        if (!c.rdx || !memory_.read(c.rdx, spec, sizeof(spec))) return kernel_error(fault);
        const int64_t seconds = int64_t(get_le(spec, 8)), nanos = int64_t(get_le(spec + 8, 8));
        if (seconds < 0 || nanos < 0 || nanos >= 1000000000 || seconds > 86400 * 365) return kernel_error(inval);
        return kernel_error(threads_.timer_event_add(c.rdi, signed32(c.rsi), uint64_t(seconds) * 1000000000 + uint64_t(nanos), c.rcx, true));
    }
    case S::timer_event_delete: case S::hrtimer_event_delete:
        return kernel_error(threads_.timer_event_delete(c.rdi, signed32(c.rsi), service == S::hrtimer_event_delete));
    case S::user_event_trigger: return kernel_error(threads_.user_event_trigger(c.rdi, signed32(c.rsi), c.rdx));
    case S::event_id: case S::event_filter: case S::event_data: case S::event_fflags:
    case S::event_error: case S::event_user_data: {
        uint8_t event[PS4Threads::event_size];
        if (!memory_.read(c.rdi, event, sizeof(event))) return kernel_error(fault);
        if (service == S::event_id) return signed64(get_le(event, 8));
        if (service == S::event_data) return signed64(get_le(event + 16, 8));
        if (service == S::event_user_data) return signed64(get_le(event + 24, 8));
        if (service == S::event_filter) {
            const uint32_t filter = uint32_t(get_le(event + 8, 2));
            return filter <= INT16_MAX ? int64_t(filter) : int64_t(filter) - 0x10000;
        }
        const uint32_t flags = uint32_t(get_le(event + 12, 4));
        return service == S::event_error && flags ? signed32(0x80020000U | flags) : int64_t(flags);
    }
    case S::errno_location: {
        const size_t index = threads_.index(thread);
        return errno_table_ && index < errno_table_size_ / 8 ? int64_t(errno_table_ + index * 8) : kernel_error(fault);
    }
    case S::nanosleep: {
        // nanosleep(const timespec* request, timespec* remaining).
        uint8_t wire[16];
        if (!memory_.read(c.rdi, wire, sizeof(wire))) return kernel_error(fault);
        const int64_t seconds = signed64(get_le(wire, 8)), nanoseconds = signed64(get_le(wire + 8, 8));
        if (seconds < 0 || nanoseconds < 0 || nanoseconds >= 1000000000) return kernel_error(inval);
        const Error slept = threads_.sleep(uint64_t(seconds) * 1000000 + uint64_t(nanoseconds) / 1000);
        if (c.rsi && (!write(c.rsi, 0, 8) || !write(c.rsi + 8, 0, 8))) return kernel_error(fault);
        return kernel_error(slept);
    }
    case S::usleep: return kernel_error(threads_.sleep(c.rdi));
    case S::page_size: return 16384; // PS4 pages are 16 KiB.
    case S::yield: std::this_thread::yield(); return 0;
    case S::thread_equal: return c.rdi == c.rsi;
    case S::key_create: return kernel_error(threads_.key_create(c.rdi, c.rsi));
    case S::key_delete: return kernel_error(threads_.key_delete(c.rdi));
    case S::get_specific: return int64_t(threads_.get_specific(c.rdi, thread));
    case S::set_specific: return kernel_error(threads_.set_specific(c.rdi, c.rsi, thread));
    case S::rwlock_init: return kernel_error(threads_.rwlock_init(c.rdi));
    case S::rwlock_destroy: return kernel_error(threads_.rwlock_destroy(c.rdi));
    case S::rwlock_rdlock: return kernel_error(threads_.rwlock_lock(c.rdi, thread, false, true));
    case S::rwlock_wrlock: return kernel_error(threads_.rwlock_lock(c.rdi, thread, true, true));
    case S::rwlock_tryrdlock: return kernel_error(threads_.rwlock_lock(c.rdi, thread, false, false));
    case S::rwlock_trywrlock: return kernel_error(threads_.rwlock_lock(c.rdi, thread, true, false));
    case S::rwlock_unlock: return kernel_error(threads_.rwlock_unlock(c.rdi, thread));
    // scePthreadGetprio(thread, int* prio): the default priority, 700.
    case S::thread_getprio: return write(c.rsi, 700, 4) ? 0 : kernel_error(fault);
    // Affinity masks: the 7 cores a game may use.
    case S::thread_getaffinity: return write(c.rsi, 0x7f, 8) ? 0 : kernel_error(fault);
    case S::attr_getaffinity:
        if (const Error e = threads_.attr_accept(c.rdi)) return kernel_error(e);
        return write(c.rsi, 0x7f, 8) ? 0 : kernel_error(fault);
    // pthread_attr_get_np(thread, attr*): the attribute object keeps its defaults.
    case S::attr_get_np: return kernel_error(threads_.attr_accept(c.rsi));
    case S::sigfillset: // sigset_t: 128 bits.
        return write(c.rdi, UINT64_MAX, 8) && write(c.rdi + 8, UINT64_MAX, 8) ? 0 : kernel_error(fault);
    case S::signal: return 0; // SIG_DFL: signals are never delivered.
    // sigset_t: 128 bits; signal numbers 1 to 128.
    case S::sigset_empty: return write(c.rdi, 0, 8) && write(c.rdi + 8, 0, 8) ? 0 : kernel_error(fault);
    case S::sigset_add: case S::sigset_del: case S::sigset_member: {
        const int32_t number = signed32(c.rsi);
        if (number < 1 || number > 128) return kernel_error(inval);
        uint8_t set[16];
        if (!c.rdi || !memory_.read(c.rdi, set, sizeof(set))) return kernel_error(fault);
        const unsigned bit = unsigned(number - 1);
        if (service == S::sigset_member) return (set[bit / 8] >> (bit % 8)) & 1;
        if (service == S::sigset_add) set[bit / 8] = uint8_t(set[bit / 8] | (1u << (bit % 8)));
        else set[bit / 8] = uint8_t(set[bit / 8] & ~(1u << (bit % 8)));
        return memory_.write(c.rdi, set, sizeof(set)) ? 0 : kernel_error(fault);
    }
    // pthread_sigmask/sigprocmask(how, set*, old*): nothing is blocked.
    case S::sig_mask: {
        const int32_t how = signed32(c.rdi);
        if (c.rsi && (how < 1 || how > 3)) return kernel_error(inval); // SIG_BLOCK, UNBLOCK, SETMASK
        return !c.rdx || (write(c.rdx, 0, 8) && write(c.rdx + 8, 0, 8)) ? 0 : kernel_error(fault);
    }
    // sigaction(signal, act*, old*): the old action is the default one (32 zero bytes).
    case S::sig_action: {
        const int32_t number = signed32(c.rdi);
        if (number < 1 || number > 128 || number == 9 || number == 17 || number == 32) return kernel_error(inval); // KILL, STOP, THR
        if (!c.rdx) return 0;
        for (uint64_t at = 0; at < 32; at += 8) if (!write(c.rdx + at, 0, 8)) return kernel_error(fault);
        return 0;
    }
    // sigaltstack(stack*, old*): {sp, size, flags}, none set up (SS_DISABLE).
    case S::sig_altstack:
        if (!c.rsi) return 0;
        return write(c.rsi, 0, 8) && write(c.rsi + 8, 0, 8) && write(c.rsi + 16, 4, 8) ? 0 : kernel_error(fault);
    // pthread_setcancelstate/type(new, old*): the old one is ENABLE / DEFERRED (0).
    case S::optional_zero: return !c.rsi || write(c.rsi, 0, 4) ? 0 : kernel_error(fault);
    // pthread_getaffinity_np(thread, size, set*), pthread_attr_getaffinity_np(attr, size, set*):
    // the 7 cores a game may use.
    case S::affinity_np: {
        const uint64_t bytes = std::min<uint64_t>(c.rsi, 128);
        if (!c.rdx || !bytes) return kernel_error(inval);
        for (uint64_t at = 0; at < bytes; ++at) if (!write(c.rdx + at, at ? 0 : 0x7f, 1)) return kernel_error(fault);
        return 0;
    }
    // sceKernelError(errno): the Orbis code of a POSIX error.
    case S::kernel_error_code: {
        const int32_t posix_error = signed32(c.rdi);
        return posix_error ? signed32(0x80020000U + uint32_t(posix_error)) : 0;
    }
    case S::kernel_timezone: return !c.rdi || write(c.rdi, 0, 8) ? 0 : kernel_error(fault); // {minuteswest, dsttime}
    case S::open_psid: {
        static constexpr uint8_t psid[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
        return c.rdi && memory_.write(c.rdi, psid, sizeof(psid)) ? 0 : kernel_error(inval);
    }
    // The highest SDK version the system (9.00) accepts.
    case S::allowed_sdk: return c.rdi && write(c.rdi, 0x09008fff, 4) ? 0 : kernel_error(inval);
    // libSceZlib. Initialize(buffer, size) (the work buffer is not needed), Finalize().
    case S::zlib_init: case S::zlib_finalize: {
        std::lock_guard<std::mutex> guard(zlib_lock_);
        if (service == S::zlib_init && zlib_ready_) return signed32(0x81120033U);      // already initialized
        if (service == S::zlib_finalize && !zlib_ready_) return signed32(0x81120032U); // not initialized
        zlib_ready_ = service == S::zlib_init;
        zlib_finished_.clear();
        zlib_results_.clear();
        zlib_next_ = 1;
        ++zlib_epoch_;
        zlib_finished_cv_.notify_all();
        return 0;
    }
    // Inflate(src, u32 srcLength, dst, u32 dstLength, u64* requestId): a zlib stream
    // into at most 64 KiB (a multiple of 2 KiB), finished before it returns.
    case S::zlib_inflate: {
        const uint32_t source_length = uint32_t(c.rsi), room = uint32_t(c.rcx);
        {
            std::lock_guard<std::mutex> guard(zlib_lock_);
            if (!zlib_ready_) return signed32(0x81120032U);
        }
        if (!c.rdi || !source_length || !c.rdx || !room || !c.r8 || room > 0x10000 || room % 0x800)
            return signed32(0x81120016U); // invalid
        // The stream as far as it is mapped: a game may pass the rest of its buffer.
        std::vector<uint8_t> source(std::min<uint32_t>(source_length, 0x40000));
        size_t have = 0;
        while (have < source.size()) {
            const size_t piece = std::min<size_t>(source.size() - have, 0x1000 - ((c.rdi + have) & 0xfff));
            if (!memory_.read(c.rdi + have, source.data() + have, piece)) break;
            have += piece;
        }
        std::vector<uint8_t> out(room);
        size_t written = 0;
        const InflateStatus inflated = zlib_uncompress(source.data(), have, out.data(), out.size(), written);
        if (written && !memory_.write(c.rdx, out.data(), written)) return signed32(0x8112000EU); // fault
        std::lock_guard<std::mutex> guard(zlib_lock_);
        if (!zlib_ready_) return signed32(0x81120032U);
        const uint64_t id = zlib_next_++;
        if (!write(c.r8, id, 8)) return signed32(0x8112000EU);
        const int32_t status = inflated == InflateStatus::ok ? 0
                             : inflated == InflateStatus::no_space ? signed32(0x8112001CU)  // no space
                                                                   : signed32(0x811200FFU); // fatal
        zlib_results_[id] = {uint32_t(written), status};
        while (zlib_results_.size() > 4096) zlib_results_.erase(zlib_results_.begin());
        zlib_finished_.push_back(id);
        zlib_finished_cv_.notify_all();
        return 0;
    }
    // WaitForDone(u64* requestId, const u32* timeoutMs): the next finished request,
    // no timeout without one.
    case S::zlib_wait: {
        if (!c.rdi) return signed32(0x81120016U);
        uint32_t timeout_ms = 0;
        if (c.rsi) {
            uint8_t wire[4];
            if (!memory_.read(c.rsi, wire, sizeof(wire))) return signed32(0x8112000EU);
            timeout_ms = uint32_t(get_le(wire, 4));
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        std::unique_lock<std::mutex> guard(zlib_lock_);
        if (!zlib_ready_) return signed32(0x81120032U);
        const uint64_t epoch = zlib_epoch_;
        while (zlib_finished_.empty()) {
            if (c.rsi && std::chrono::steady_clock::now() >= deadline) return signed32(0x81120027U); // timed out
            const auto slice = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
            zlib_finished_cv_.wait_until(guard, c.rsi ? std::min(deadline, slice) : slice);
            if (zlib_epoch_ != epoch || !zlib_ready_) return signed32(0x81120032U); // finalized meanwhile
        }
        const uint64_t id = zlib_finished_.front();
        zlib_finished_.pop_front();
        guard.unlock();
        return write(c.rdi, id, 8) ? 0 : signed32(0x8112000EU);
    }
    // libScePngDec. QueryMemorySize/Create({u32 size, u32 attribute, u32 maxImageWidth}*...):
    // the work memory is not used; the handle is its address.
    case S::png_query: case S::png_create: {
        constexpr int64_t invalid_addr = int32_t(0x80690001U), invalid_size = int32_t(0x80690002U), invalid_param = int32_t(0x80690003U);
        uint8_t param[12];
        if (!c.rdi || !memory_.read(c.rdi, param, sizeof(param))) return invalid_param;
        const uint32_t attribute = uint32_t(get_le(param + 4, 4)), max_width = uint32_t(get_le(param + 8, 4));
        if (attribute > 1) return service == S::png_query ? invalid_addr : invalid_param; // as shadPS4
        if (max_width - 1 > 1000000) return invalid_size;
        if (service == S::png_query) return 16;
        if (!c.rsi || !c.rcx) return invalid_addr;
        return write(c.rcx, c.rsi, 8) ? 0 : invalid_addr;
    }
    case S::png_delete: return c.rdi ? 0 : int32_t(0x80690004U);
    // ParseHeader({png*, u32 size}*, info*) and Decode(handle, {png*, image*, u32 pngSize,
    // u32 imageSize, u16 format (0 RGBA, 1 BGRA), u16 alpha, u32 pitch}*, info*).
    // info: u32 width, height, u16 color space, bit depth, u32 flags (1 Adam7, 2 tRNS).
    case S::png_parse_header: case S::png_decode: {
        constexpr int64_t invalid_addr = int32_t(0x80690001U), invalid_size = int32_t(0x80690002U), invalid_param = int32_t(0x80690003U),
                          invalid_data = int32_t(0x80690010U), decode_error = int32_t(0x80690012U);
        const bool decoding = service == S::png_decode;
        if (decoding && !c.rdi) return int32_t(0x80690004U); // invalid handle
        const uint64_t param_at = decoding ? c.rsi : c.rdi, info_at = decoding ? c.rdx : c.rsi;
        uint8_t param[32]{};
        if (!param_at || !memory_.read(param_at, param, decoding ? 32 : 16)) return invalid_param;
        const uint64_t png = get_le(param, 8), image = decoding ? get_le(param + 8, 8) : 0;
        const uint32_t png_size = uint32_t(get_le(param + (decoding ? 16 : 8), 4));
        if (!png || (decoding && !image)) return invalid_addr;
        const uint32_t image_size = uint32_t(get_le(param + 20, 4)), format = uint32_t(get_le(param + 24, 2));
        const uint8_t alpha = uint8_t(get_le(param + 26, 2)); // the low byte, as libpng's filler
        uint32_t pitch = uint32_t(get_le(param + 28, 4));
        if (decoding && format > 1) return invalid_param;
        // The file as far as it is mapped.
        std::vector<uint8_t> file(std::min<uint32_t>(png_size, 64u << 20));
        size_t have = 0;
        while (have < file.size()) {
            const size_t piece = std::min<size_t>(file.size() - have, 0x1000 - ((png + have) & 0xfff));
            if (!memory_.read(png + have, file.data() + have, piece)) break;
            have += piece;
        }
        PngInfo info;
        if (png_read_info(file.data(), have, info) != PngStatus::ok) return invalid_data;
        auto put_info = [&]() {
            static constexpr uint8_t space[7] = {2, 0, 3, 4, 18, 0, 19}; // gray, RGB, CLUT, gray+alpha, RGBA
            uint8_t wire[16]{};
            put_le(wire, 0, info.width, 4); put_le(wire, 4, info.height, 4);
            put_le(wire, 8, space[info.color_type], 2); put_le(wire, 10, info.bit_depth, 2);
            put_le(wire, 12, (info.interlace ? 1u : 0u) | (info.trns ? 2u : 0u), 4);
            return memory_.write(info_at, wire, sizeof(wire));
        };
        if (!decoding) return info_at && put_info() ? 0 : invalid_addr;
        if (!pitch) pitch = info.width * 4;
        const uint64_t needed = (uint64_t(info.height) - 1) * pitch + uint64_t(info.width) * 4;
        if (pitch < uint64_t(info.width) * 4 || needed > image_size || needed > (1u << 30)) return invalid_size;
        std::vector<uint8_t> pixels(static_cast<size_t>(needed));
        const PngStatus decoded = maxps4::png_decode(file.data(), have, pixels.data(), pixels.size(), pitch, format == 1, alpha, info);
        if (decoded != PngStatus::ok) return decoded == PngStatus::unsupported ? invalid_size : decode_error;
        // Each row's pixels; the padding past them is the game's.
        for (uint64_t y = 0; y < info.height; ++y)
            if (!memory_.write(image + y * pitch, pixels.data() + y * pitch, size_t(info.width) * 4)) return invalid_addr;
        if (info_at && !put_info()) return invalid_addr;
        return info.width > 32767 || info.height > 32767 ? 0 : int64_t(info.width << 16 | info.height);
    }
    // libSceAudioIn. Open(user, type, index, u32 samples, u32 rate, u32 format):
    // 1 to 2048 samples, 16 or 48 kHz, S16 mono (0) or stereo (2); the handle
    // is 0x30000000 | type << 16 | port, as shadPS4 makes it.
    case S::audioin_open: {
        const uint32_t type = uint32_t(c.rsi), samples = uint32_t(c.rcx), rate = uint32_t(c.r8), format = uint32_t(c.r9);
        if (!samples || samples > 2048) return int32_t(0x80260102U);  // invalid size
        if (format != 0 && format != 2) return int32_t(0x80260106U);  // invalid parameter
        if (rate != 16000 && rate != 48000) return int32_t(0x80260103U); // invalid rate
        std::lock_guard<std::mutex> guard(audio_in_lock_);
        for (size_t port = 0; port < audio_in_ports_.size(); ++port) {
            AudioInPort& p = audio_in_ports_[port];
            if (p.open) continue;
            p = AudioInPort{true, samples, format == 2 ? 2u : 1u, rate, {}};
            return int64_t(0x30000000U | (type & 0xff) << 16 | uint32_t(port));
        }
        return int32_t(0x80260107U); // port full
    }
    // Input(handle, s16* buffer), Close(handle), GetSilentState(handle).
    case S::audioin_input: case S::audioin_close: case S::audioin_silent: {
        const uint32_t handle = uint32_t(c.rdi), port = handle & 0xff;
        if ((handle & 0x7f000000U) != 0x30000000U || port >= audio_in_ports_.size()) return int32_t(0x80260101U); // invalid handle
        std::unique_lock<std::mutex> guard(audio_in_lock_);
        AudioInPort& p = audio_in_ports_[port];
        if (!p.open) return int32_t(0x80260109U); // not opened
        if (service == S::audioin_close) { p.open = false; return 0; }
        if (service == S::audioin_silent) return 1; // DEVICE_NONE
        if (!c.rsi) return int32_t(0x80260105U); // invalid pointer
        // The next block is ready one block's duration after the last one.
        const auto block = std::chrono::microseconds(uint64_t(p.samples) * 1000000 / p.rate);
        const auto now = std::chrono::steady_clock::now();
        if (p.next + block < now) p.next = now; // first block, or the game fell behind
        p.next += block;
        const auto ready = p.next;
        const uint32_t samples = p.samples, bytes = p.samples * p.channels * 2;
        guard.unlock();
        std::this_thread::sleep_until(ready);
        const std::vector<uint8_t> silence(bytes, 0);
        return memory_.write(c.rsi, silence.data(), silence.size()) ? int64_t(samples) : int32_t(0x80260105U);
    }
    // GetResult(u64 requestId, u32* dstLength, s32* status).
    case S::zlib_result: {
        std::lock_guard<std::mutex> guard(zlib_lock_);
        if (!zlib_ready_) return signed32(0x81120032U);
        if (!c.rsi || !c.rdx) return signed32(0x81120016U);
        const auto found = zlib_results_.find(c.rdi);
        if (found == zlib_results_.end()) return signed32(0x81120002U); // not found
        return write(c.rsi, found->second.length, 4) && write(c.rdx, uint32_t(found->second.status), 4) ? 0 : signed32(0x8112000EU);
    }
    // sceKernelConvertUtcToLocaltime(time, time_t* local, Timesec* st, u64* dst):
    // the local time zone is UTC.
    case S::utc_to_local:
        if (c.rsi && !write(c.rsi, c.rdi, 8)) return kernel_error(fault);
        if (c.rdx && (!write(c.rdx, c.rdi, 8) || !write(c.rdx + 8, 0, 8))) return kernel_error(fault);
        if (c.rcx && !write(c.rcx, 0, 8)) return kernel_error(fault);
        return 0;
    // sceKernelConvertLocaltimeToUtc(time, unused, time_t* utc, Timezone* tz, s32* dst).
    case S::local_to_utc:
        if (!c.r8 && !c.rcx) return kernel_error(inval);
        if (c.rcx && !write(c.rcx, 0, 8)) return kernel_error(fault);
        if (c.rdx && !write(c.rdx, c.rdi, 8)) return kernel_error(fault);
        if (c.r8 && !write(c.r8, 0, 4)) return kernel_error(fault);
        return 0;
    case S::write: case S::pread: case S::pwrite: case S::fsync: case S::ftruncate: case S::truncate:
    case S::mkdir: case S::rmdir: case S::rename: case S::unlink: case S::getdirentries: {
        std::lock_guard<std::mutex> guard(lock_);
        if (!threads_.known(thread)) return kernel_error(inval);
        try { return file_service(service, c); } catch (const std::bad_alloc&) { return kernel_error(nomem); }
    }
    case S::direct_size: case S::direct_allocate: case S::direct_release:
    case S::direct_map: case S::flexible_map: case S::posix_mmap:
    case S::direct_available: case S::direct_allocate_main: case S::flexible_map_unnamed: case S::flexible_release:
    case S::virtual_query: case S::query_protection: case S::sdk_version: case S::system_version:
    case S::reserve_range: case S::mtype_protect: case S::direct_query: case S::direct_type:
    case S::flexible_available: case S::pool_reserve: case S::pool_commit: case S::pool_decommit:
        return memory_service(service, c);
    // MapDirectMemory2(void** addr, len, type, prot, flags, physical, alignment):
    // MapDirectMemory with a memory type (not kept), the alignment on the stack.
    case S::direct_map2: {
        uint8_t alignment[8];
        if (!c.rsp || c.rsp > UINT64_MAX - 16 || !memory_.read(c.rsp + 8, alignment, 8)) return kernel_error(fault);
        return memory_service(S::direct_map, {c.rdi, c.rsi, c.rcx, c.r8, c.r9, get_le(alignment, 8)});
    }
    // MemoryPoolExpand(start, end, length, alignment, s64* physical): direct memory for the pool.
    case S::pool_expand: return memory_service(S::direct_allocate, {c.rdi, c.rsi, c.rdx, c.rcx, 0, c.r8});
    // Getdents(fd, buffer, size): Getdirentries without the position.
    case S::getdents: {
        std::lock_guard<std::mutex> guard(lock_);
        if (!threads_.known(thread)) return kernel_error(inval);
        try { return file_service(S::getdirentries, {c.rdi, c.rsi, c.rdx, 0}); }
        catch (const std::bad_alloc&) { return kernel_error(nomem); }
    }
    // AioSubmitRead/WriteCommands(requests, count, priority, s32* id): done at
    // once, as shadPS4. Request (40 bytes): s64 offset, s64 size, void* buffer,
    // result* {s64 value, u32 state: completed 3, aborted 4}, s32 fd. Every
    // submission shares id 1, always complete for AioWaitRequest.
    case S::aio_read: case S::aio_write: case S::aio_read_multiple: case S::aio_write_multiple: {
        if (!c.rdi || !c.rcx) return kernel_error(fault);
        const bool multiple = service == S::aio_read_multiple || service == S::aio_write_multiple;
        const bool reading = service == S::aio_read || service == S::aio_read_multiple;
        const int32_t count = signed32(c.rsi);
        if (count < 0) return kernel_error(inval);
        std::lock_guard<std::mutex> guard(lock_);
        if (!threads_.known(thread)) return kernel_error(inval);
        for (int32_t i = 0; i < count; ++i) {
            uint8_t r[40];
            if (!memory_.read(c.rdi + uint64_t(i) * 40, r, sizeof(r))) return kernel_error(fault);
            int64_t done;
            try {
                done = file_service(reading ? S::pread : S::pwrite,
                                    {uint64_t(signed32(uint32_t(get_le(r + 32, 4)))), get_le(r + 16, 8), get_le(r + 8, 8), get_le(r, 8)});
            } catch (const std::bad_alloc&) { done = kernel_error(nomem); }
            const uint64_t result = get_le(r + 24, 8);
            if (result && (!write(result, uint64_t(done), 8) || !write(result + 8, done < 0 ? 4 : 3, 4))) return kernel_error(fault);
            // SubmitReadCommandsMultiple(requests, count, priority, ids[]): an id per request.
            if (multiple && !write(c.rcx + 4ull * uint64_t(i), uint64_t(i) + 1, 4)) return kernel_error(fault);
        }
        return multiple || write(c.rcx, 1, 4) ? 0 : kernel_error(fault);
    }
    // PollRequests / WaitRequests / CancelRequests(ids[], count, s32 states[]): all done (3).
    case S::aio_states: {
        if (!c.rdx) return kernel_error(fault);
        const int32_t count = signed32(c.rsi);
        if (count < 0) return kernel_error(inval);
        for (int32_t i = 0; i < count; ++i)
            if (!write(c.rdx + 4ull * uint64_t(i), 3, 4)) return kernel_error(fault);
        return 0;
    }
    // AioWaitRequest(id, s32* state, u32* usec).
    case S::aio_wait: return write(c.rsi, 3, 4) ? 0 : kernel_error(fault);
    // BatchMap(entries, count, s32* done) / BatchMap2(..., flags): BatchMap maps
    // at the given addresses. Entry (32 bytes): void* start, u64 offset, u64
    // length, u8 protection, u8 type, u16, s32 operation: map direct 0, unmap
    // 1, protect 2, map flexible 3, type protect 4. Stops at the first error;
    // *done counts the entries carried out.
    case S::batch_map: case S::batch_map2: {
        const uint64_t flags = service == S::batch_map ? 0x10 : c.rcx;
        const int32_t count = signed32(c.rsi);
        if (!c.rdi || count < 0) return kernel_error(inval);
        int64_t result = 0;
        int32_t done = 0;
        for (; done < count; ++done) {
            // Reject a wrapped guest range before it aliases a low address.
            if (c.rdi > UINT64_MAX - uint64_t(done) * 32 - 31) { result = kernel_error(fault); break; }
            const uint64_t entry = c.rdi + uint64_t(done) * 32;
            uint8_t e[32];
            if (!memory_.read(entry, e, sizeof(e))) { result = kernel_error(fault); break; }
            const uint64_t start = get_le(e, 8), offset = get_le(e + 8, 8), length = get_le(e + 16, 8);
            const uint64_t protection = e[24];
            switch (signed32(uint32_t(get_le(e + 28, 4)))) {
            case 0: result = memory_service(S::direct_map, {entry, length, protection, flags, offset, 0}); break;
            case 1: result = memory_service(S::flexible_release, {start, length}); break;
            case 2: case 4: result = memory_service(S::mtype_protect, {start, length, e[25], protection}); break;
            case 3: result = memory_service(S::flexible_map_unnamed, {entry, length, protection, flags}); break;
            default: result = kernel_error(inval); break;
            }
            {
                // The last entries, for the stop report.
                char line[160];
                std::snprintf(line, sizeof line, "op %d 0x%llx +0x%llx phys 0x%llx prot 0x%llx type %u -> %lld",
                              signed32(uint32_t(get_le(e + 28, 4))), (unsigned long long)start, (unsigned long long)length,
                              (unsigned long long)offset, (unsigned long long)protection, unsigned(e[25]), (long long)result);
                std::lock_guard<std::mutex> guard(lock_);
                batch_log_.push_back(line);
                if (batch_log_.size() > 12) batch_log_.erase(batch_log_.begin());
            }
            if (result) break;
        }
        if (c.rdx && !write(c.rdx, uint32_t(done), 4)) return kernel_error(fault);
        return result;
    }
    // sceKernelMemoryPoolBatch(entries, count, s32* processed, flags): entry
    // (32 bytes): u32 opcode, u32 flags, void* address, u64 length, u8
    // protection, u8 type. Commit 1, decommit 2, protect 3, type protect 4;
    // move (5) and others refused. Stops at the first error.
    case S::pool_batch: {
        const int32_t count = signed32(c.rsi);
        if (!c.rdi || count < 0) return kernel_error(inval);
        int64_t result = 0;
        int32_t done = 0;
        for (; done < count; ++done) {
            if (c.rdi > UINT64_MAX - uint64_t(done) * 32 - 31) { result = kernel_error(fault); break; }
            uint8_t e[32];
            if (!memory_.read(c.rdi + uint64_t(done) * 32, e, sizeof(e))) { result = kernel_error(fault); break; }
            const uint64_t flags = get_le(e + 4, 4), start = get_le(e + 8, 8), length = get_le(e + 16, 8);
            switch (get_le(e, 4)) {
            case 1: result = memory_service(S::pool_commit, {start, length, e[25], e[24], flags}); break;
            case 2: result = memory_service(S::pool_decommit, {start, length, flags}); break;
            case 3: case 4: result = memory_service(S::mtype_protect, {start, length, e[25], e[24]}); break;
            default: result = kernel_error(inval); break;
            }
            if (result) break;
        }
        if (c.rdx && !write(c.rdx, uint32_t(done), 4)) return kernel_error(fault);
        return result;
    }
    case S::proc_param: return int64_t(process_param_);
    // sceLibcHeapGetTraceInfo(info{u64 size; u32 flag, get_segment_info;
    // u64* mspace_atomic_id_mask; u64* mstate_table}), as shadPS4: no segment
    // info, a zero mask and a zeroed 64-entry table that libc's heap updates.
    // sceVideoOutGetBufferLabelAddress(handle, uintptr_t* labels): the 16
    // buffer labels a game may poll before drawing into a buffer again. Flips
    // here present a copy at once: every label stays 0, every buffer free.
    // Returns the label count, 16.
    case S::video_label_address: {
        if (!c.rsi) return signed32(0x80290002U);
        if (!videoout_.is_port(c.rdi)) return signed32(0x8029000BU);
        std::lock_guard<std::mutex> guard(lock_);
        if (!video_labels_ && (!dynamic_ ||
                dynamic_->place(0, PS4VirtualMemory::page_size, 0, 3, false, video_labels_))) {
            video_labels_ = 0;
            return kernel_error(nomem);
        }
        return write(c.rsi, video_labels_, 8) ? 16 : signed32(0x80290002U);
    }
    case S::heap_trace_info: {
        uint8_t size[8];
        if (!c.rdi || !memory_.read(c.rdi, size, 8)) return kernel_error(fault);
        if (get_le(size, 8) < 0x20) return kernel_error(inval);
        std::lock_guard<std::mutex> guard(lock_);
        if (!heap_trace_ && (!dynamic_ ||
                dynamic_->place(0, PS4VirtualMemory::page_size, 0, 3, false, heap_trace_))) {
            heap_trace_ = 0;
            return kernel_error(nomem);
        }
        return write(c.rdi + 12, 0, 4) && write(c.rdi + 16, heap_trace_, 8) &&
               write(c.rdi + 24, heap_trace_ + 8, 8) ? 0 : kernel_error(fault);
    }
    // sceSystemServiceParamGetInt(id, s32* value): language 1 (English US),
    // cross to enter (1000), UTC with default formats and no parental level.
    case S::system_param_int: {
        constexpr int64_t parameter_error = int32_t(0x80A10003);
        int32_t value = 0;
        switch (c.rdi) {
        case 1: value = system_language_; break;
        case 2: case 3: case 4: case 5: case 7: value = 0; break;
        case 1000: value = 1; break;
        default: return parameter_error;
        }
        if (!c.rsi) return parameter_error;
        return write(c.rsi, uint32_t(value), 4) ? 0 : kernel_error(fault);
    }
    // sceSystemServiceGetStatus(status): no events, in the foreground, CPU
    // mode 7 normal (offset 6); 128 reserved bytes stay zero.
    case S::system_status: {
        if (!c.rdi) return int32_t(0x80A10003);
        const uint8_t status[136] = {0, 0, 0, 0, 0, 0, 1};
        return memory_.write(c.rdi, status, sizeof(status)) ? 0 : kernel_error(fault);
    }
    case S::system_event: return int32_t(0x80A10004); // No event.
    // Barrier(barrier_t*, attr, count[, name]): a handle in the barrier_t.
    case S::barrier_init: {
        if (!c.rdi || !c.rdx || c.rdx > UINT32_MAX) return kernel_error(inval);
        auto barrier = std::make_shared<Barrier>();
        barrier->count = uint32_t(c.rdx);
        uint64_t handle;
        { std::lock_guard<std::mutex> guard(barriers_lock_); handle = 0xBA00000000ull + next_barrier_++; barriers_[handle] = barrier; }
        return write(c.rdi, handle, 8) ? 0 : kernel_error(fault);
    }
    // The last of `count` threads to arrive is the serial one (-1,
    // PTHREAD_BARRIER_SERIAL_THREAD) and wakes the others (0).
    case S::barrier_wait: case S::barrier_destroy: {
        uint8_t cell[8];
        if (!c.rdi || !memory_.read(c.rdi, cell, sizeof(cell))) return kernel_error(inval);
        std::shared_ptr<Barrier> barrier;
        {
            std::lock_guard<std::mutex> guard(barriers_lock_);
            const auto found = barriers_.find(get_le(cell, 8));
            if (found == barriers_.end()) return kernel_error(inval);
            barrier = found->second;
            if (service == S::barrier_destroy) {
                std::lock_guard<std::mutex> held(barrier->lock);
                if (barrier->arrived) return kernel_error(busy);
                barriers_.erase(found);
                return write(c.rdi, 0, 8) ? 0 : kernel_error(fault);
            }
        }
        std::unique_lock<std::mutex> held(barrier->lock);
        if (++barrier->arrived == barrier->count) {
            barrier->arrived = 0;
            ++barrier->generation;
            barrier->woken.notify_all();
            return -1;
        }
        const uint64_t generation = barrier->generation, epoch = barrier_epoch_.load();
        while (barrier->generation == generation && barrier_epoch_.load() == epoch)
            barrier->woken.wait_for(held, std::chrono::milliseconds(100));
        return 0;
    }
    case S::barrierattr_init: return write(c.rdi, 1, 8) ? 0 : kernel_error(inval);
    case S::system_param_string: {
        static const char name[] = "MaxPS4";
        if (!c.rsi || !c.rdx) return int32_t(0x80A10003);
        const size_t n = std::min<size_t>(sizeof(name), size_t(c.rdx));
        char text[sizeof(name)] = {};
        std::memcpy(text, name, n - 1);
        return memory_.write(c.rsi, text, n) ? 0 : kernel_error(fault);
    }
    // sceAvPlayerInit(init data) returns the player itself; InitEx(init data,
    // SceAvPlayerHandle*) writes it. No video is ever decoded (see avplayer_init).
    case S::avplayer_init: return int64_t(0x4156500000ull + media_handles_.fetch_add(1) + 1);
    case S::avplayer_init_ex:
        if (!c.rsi) return int32_t(0x806A0001);
        return write(c.rsi, 0x4156500000ull + media_handles_.fetch_add(1) + 1, 8) ? 0 : int32_t(0x806A0001);
    // Ngs2: SystemCreate(WithAllocator)(option, buffer or allocator, Handle*),
    // RackCreate(WithAllocator)(system, rack id, option, buffer or allocator,
    // Handle*), RackGetVoiceHandle(rack, voice index, Handle*).
    case S::ngs2_system_create: case S::ngs2_rack_create: case S::ngs2_voice_handle: {
        const uint64_t out = service == S::ngs2_rack_create ? c.r8 : c.rdx;
        if (!out) return int32_t(0x804A0230);
        return write(out, 0x4E47530000ull + media_handles_.fetch_add(1) + 1, 8) ? 0 : int32_t(0x804A0230);
    }
    // SystemQueryBufferSize(option, ContextBufferInfo*), RackQueryBufferSize(rack
    // id, option, ContextBufferInfo*): a 64 KiB host buffer (hostBufferSize at +8).
    // SystemResetOption(OrbisNgs2SystemOption*): the defaults (shadPS4): 64
    // bytes, no name or flags, 512 grain samples at most, 256, 48 kHz.
    case S::ngs2_reset_option: {
        if (!c.rdi) return int32_t(0x804A0080);
        uint8_t option[64]{};
        put_le(option, 0, sizeof option, 8);
        put_le(option, 28, 512, 4); put_le(option, 32, 256, 4); put_le(option, 36, 48000, 4);
        return memory_.write(c.rdi, option, sizeof option) ? 0 : int32_t(0x804A0080);
    }
    case S::ngs2_system_query: case S::ngs2_rack_query: {
        const uint64_t info = service == S::ngs2_system_query ? c.rsi : c.rdx;
        if (!info) return int32_t(0x804A0230);
        return write(info + 8, 0x10000, 8) ? 0 : int32_t(0x804A0230);
    }
    // SystemRender(system, RenderBufferInfo[{buffer, size, waveform, channels}], count): silence.
    case S::ngs2_render: {
        if (!c.rsi && c.rdx) return int32_t(0x804A0230);
        static const uint8_t zeros[4096] = {};
        for (uint32_t k = 0; k < uint32_t(c.rdx) && k < 16; ++k) {
            uint8_t info[16];
            if (!memory_.read(c.rsi + 24ull * k, info, sizeof(info))) return int32_t(0x804A0230);
            const uint64_t buffer = get_le(info, 8), size = std::min<uint64_t>(get_le(info + 8, 8), 1u << 20);
            for (uint64_t done = 0; buffer && done < size; done += sizeof(zeros))
                if (!memory_.write(buffer + done, zeros, size_t(std::min<uint64_t>(sizeof(zeros), size - done)))) break;
        }
        return 0;
    }
    // VoiceGetState(voice, state*, size), SystemGetInfo / RackGetInfo(handle,
    // info*, size): zeros (an idle voice, nothing playing).
    case S::ngs2_info: {
        if (!c.rsi) return int32_t(0x804A0230);
        static const uint8_t zeros[256] = {};
        return memory_.write(c.rsi, zeros, size_t(std::min<uint64_t>(c.rdx, sizeof(zeros)))) ? 0 : int32_t(0x804A0230);
    }
    case S::ngs2_state_flags: return c.rsi && write(c.rsi, 0, 4) ? 0 : int32_t(0x804A0230);
    case S::module_info_from_addr: return kernel_error(srch);
    case S::succeed: return 0;
    default: handled = false; return 0;
    }
}
int64_t PS4Libkernel::memory_service(PS4KernelService service, const PS4KernelCall& c) {
    using S = PS4KernelService;
    // The PS4's direct memory: 5056 MiB of physical address space.
    constexpr uint64_t direct_total = uint64_t(5056) * 1024 * 1024, page = PS4VirtualMemory::page_size;
    if (service == S::direct_size) return int64_t(direct_total);
    auto put = [&](uint64_t address, uint64_t value, size_t width) {
        uint8_t wire[8]; put_le(wire, 0, value, width); return address && memory_.write(address, wire, width);
    };
    // GetCompiledSdkVersion(s32*): the SDK the game reports building with does
    // not change anything here; 9.00. GetSystemSwVersion(info*): u64 size 0x28,
    // char text[0x1c], u32 hex version.
    if (service == S::sdk_version) return put(c.rdi, 0x09008001, 4) ? 0 : kernel_error(fault);
    if (service == S::system_version) {
        uint8_t info[0x28]{};
        put_le(info, 0, sizeof(info), 8);
        std::memcpy(info + 8, " 9.000", 6);
        put_le(info, 0x24, 0x09008001, 4);
        return c.rdi && memory_.write(c.rdi, info, sizeof(info)) ? 0 : kernel_error(fault);
    }
    std::lock_guard<std::mutex> guard(lock_);
    if (!dynamic_) return kernel_error(nosys);
    auto aligned = [&](uint64_t value) { return value % page == 0; };
    // CPU read/write bits; GPU-only memory (0x10/0x20) is CPU read/write here,
    // since the GPU is emulated on the CPU. Execution is refused.
    auto cpu = [](uint64_t protection, uint32_t& out) {
        if (protection & ~uint64_t{0x33}) return false;
        out = uint32_t(protection & 3);
        // x86 pages are never write-only (games map CPU-write + GPU memory,
        // 0x32, for frame buffers), and the emulated GPU reads on the CPU.
        if (out & 2) out = 3;
        if (!out && (protection & 0x30)) out = 3;
        return true;
    };
    auto read_pointer = [&](uint64_t address, uint64_t& value) {
        uint8_t wire[8];
        if (!address || !memory_.read(address, wire, 8)) return false;
        value = get_le(wire, 8);
        return true;
    };
    auto write_pointer = [&](uint64_t address, uint64_t value) {
        uint8_t wire[8]; put_le(wire, 0, value, 8);
        return memory_.write(address, wire, 8);
    };
    switch (service) {
    // sceKernelAllocateDirectMemory(start, end, length, alignment, type, s64* physical):
    // the first fit in [start, end), aligned.
    case S::direct_allocate: case S::direct_allocate_main: {
        // AllocateMainDirectMemory(length, alignment, type, s64* physical): anywhere.
        const PS4KernelCall a = service == S::direct_allocate ? c :
            PS4KernelCall{0, direct_total, c.rdi, c.rsi, c.rdx, c.rcx, c.rsp};
        const int64_t start = signed64(a.rdi), end = signed64(a.rsi);
        const uint64_t length = a.rdx, alignment = a.rcx ? a.rcx : page;
        if (start < 0 || end < 0 || !length || !aligned(length) || !aligned(alignment) ||
            (alignment & (alignment - 1)) || uint32_t(a.r8) > 10 || !a.r9) return kernel_error(inval);
        if (length > direct_total) return kernel_error(again);
        const uint64_t limit = std::min<uint64_t>(uint64_t(end), direct_total);
        uint64_t candidate = (uint64_t(start) + alignment - 1) & ~(alignment - 1);
        for (const auto& [at, bytes] : direct_) {
            if (at + bytes <= candidate) continue;
            if (candidate + length <= at) break;
            candidate = (at + bytes + alignment - 1) & ~(alignment - 1);
        }
        if (candidate > limit || length > limit - candidate) return kernel_error(again);
        if (!write_pointer(a.r9, candidate)) return kernel_error(fault);
        direct_[candidate] = length;
        return 0;
    }
    // AvailableDirectMemorySize(start, end, alignment, s64* physical, size_t* size):
    // the largest free aligned gap of direct memory in [start, end).
    case S::direct_available: {
        const int64_t start = signed64(c.rdi), end = signed64(c.rsi);
        const uint64_t alignment = c.rdx ? c.rdx : page;
        if (start < 0 || end < start || !aligned(alignment) || (alignment & (alignment - 1)) || !c.r8) return kernel_error(inval);
        const uint64_t limit = std::min<uint64_t>(uint64_t(end), direct_total);
        uint64_t best_at = 0, best = 0, cursor = uint64_t(start);
        auto consider = [&](uint64_t gap_start, uint64_t gap_end) {
            const uint64_t at = (gap_start + alignment - 1) & ~(alignment - 1);
            if (at < gap_end && gap_end - at > best) { best = gap_end - at; best_at = at; }
        };
        for (const auto& [at, bytes] : direct_) {
            if (at + bytes <= cursor) continue;
            if (at >= limit) break;
            if (at > cursor) consider(cursor, std::min(at, limit));
            cursor = std::max(cursor, at + bytes);
        }
        if (cursor < limit) consider(cursor, limit);
        if (!best) return kernel_error(nomem);
        if (c.rcx && !write_pointer(c.rcx, best_at)) return kernel_error(fault);
        return write_pointer(c.r8, best) ? 0 : kernel_error(fault);
    }
    // MapFlexibleMemory(void** address, length, protection, flags): unnamed.
    case S::flexible_map_unnamed: {
        uint64_t hint = 0;
        uint32_t protection = 0;
        if (!read_pointer(c.rdi, hint)) return kernel_error(fault);
        if (!c.rsi || !aligned(c.rsi) || !cpu(c.rdx, protection)) return kernel_error(inval);
        uint64_t mapped = 0;
        const Error e = dynamic_->place(hint, c.rsi, page, protection, (c.rcx & 0x10) != 0, mapped);
        if (e) return kernel_error(e);
        return write_pointer(c.rdi, mapped) ? 0 : (dynamic_->unmap(mapped, c.rsi), kernel_error(fault));
    }
    case S::flexible_release: return kernel_error(dynamic_->unmap(c.rdi, c.rsi));
    // VirtualQuery(address, flags, info*, size): flags 1 finds the next
    // mapping. OrbisVirtualQueryInfo: start, end, offset (u64), protection,
    // memory type (s32), flag bits (flexible 1, direct 2, stack 4, pooled 8,
    // committed 16), name char[32]: 0x48 bytes. Bink warns about video memory
    // that is not direct; direct memory types are not kept (0, write-back onion).
    case S::virtual_query: {
        uint64_t start = 0, end = 0, direct = PS4VirtualMemory::not_direct;
        uint32_t protection = 0;
        if (!c.rdx || c.rcx < 0x48) return kernel_error(inval);
        if (!dynamic_->query(c.rdi, (c.rsi & 1) != 0, start, end, protection, &direct)) return kernel_error(access);
        uint8_t info[0x48]{};
        put_le(info, 0, start, 8); put_le(info, 8, end, 8);
        put_le(info, 24, protection, 4);
        const bool is_direct = direct != PS4VirtualMemory::not_direct;
        if (is_direct) put_le(info, 16, direct, 8);
        info[32] = is_direct ? 2 | 16 : 1 | 16; // Direct or flexible, committed.
        return memory_.write(c.rdx, info, sizeof(info)) ? 0 : kernel_error(fault);
    }
    // ReserveVirtualRange(void** address, length, flags, alignment): pages
    // with no access, for later fixed mappings; *address is a hint, or exact
    // with MAP_FIXED.
    case S::reserve_range: {
        uint64_t hint = 0;
        if (!read_pointer(c.rdi, hint)) return kernel_error(fault);
        if (!c.rsi || !aligned(c.rsi)) return kernel_error(inval);
        if (c.rcx && (!aligned(c.rcx) || (c.rcx & (c.rcx - 1)) || c.rcx > 0x80000000ULL))
            return kernel_error(inval);
        uint64_t mapped = 0;
        const Error e = dynamic_->place(hint, c.rsi, c.rcx ? c.rcx : page, 0, (c.rdx & 0x10) != 0, mapped);
        if (e) return kernel_error(e);
        return write_pointer(c.rdi, mapped) ? 0 : (dynamic_->unmap(mapped, c.rsi), kernel_error(fault));
    }
    // AvailableFlexibleMemorySize(size_t*): the PS4's default flexible memory,
    // 448 MiB. Flexible use is not counted apart from direct mappings.
    case S::flexible_available: return write_pointer(c.rdi, uint64_t(448) * 1024 * 1024) ? 0 : kernel_error(fault);
    // MemoryPoolReserve(address, length, alignment, flags, void** out): no
    // access until committed; 2 MiB multiples and alignment.
    case S::pool_reserve: {
        constexpr uint64_t mb2 = 2 * 1024 * 1024;
        if (!c.rsi || c.rsi % mb2 || (c.rdx && (c.rdx & (c.rdx - 1)))) return kernel_error(inval);
        uint64_t mapped = 0;
        const Error e = dynamic_->place(c.rdi, c.rsi, std::max<uint64_t>(c.rdx, mb2), 0, (c.rcx & 0x10) != 0 && c.rdi, mapped);
        if (e) return kernel_error(e);
        return write_pointer(c.r8, mapped) ? 0 : (dynamic_->unmap(mapped, c.rsi), kernel_error(fault));
    }
    // MemoryPoolCommit(address, length, type, protection, flags) /
    // Decommit(address, length, flags): 64 KiB multiples. Decommitted pages
    // lose their access, not their contents.
    case S::pool_commit: case S::pool_decommit: {
        uint32_t protection = 0;
        if (!c.rdi || !c.rsi || c.rsi % 0x10000) return kernel_error(inval);
        if (service == S::pool_commit && !cpu(c.rcx, protection)) return kernel_error(inval);
        return kernel_error(dynamic_->protect(c.rdi, c.rsi, protection));
    }
    // Mtypeprotect(address, length, memory type, protection): the type does
    // not change how the CPU sees the pages.
    case S::mtype_protect: {
        uint32_t protection = 0;
        if (!cpu(c.rcx, protection)) return kernel_error(inval);
        return kernel_error(dynamic_->protect(c.rdi, c.rsi, protection));
    }
    // DirectMemoryQuery(offset, flags, info*, size 24): the allocation holding
    // `offset` (flags 1: the first at or after it): s64 start, end, s32 type.
    // Types are not kept: 0.
    case S::direct_query: {
        if (!c.rdx || c.rcx != 24) return kernel_error(inval);
        auto it = direct_.upper_bound(c.rdi);
        if (it != direct_.begin() && std::prev(it)->first + std::prev(it)->second > c.rdi) --it;
        else if (signed32(c.rsi) != 1) return kernel_error(noent);
        if (it == direct_.end()) return kernel_error(noent);
        uint8_t info[24]{};
        put_le(info, 0, it->first, 8); put_le(info, 8, it->first + it->second, 8);
        return memory_.write(c.rdx, info, sizeof(info)) ? 0 : kernel_error(fault);
    }
    // GetDirectMemoryType(physical, s32* type, void** start, void** end): the
    // allocated range holding it; memory types are not kept (0, write-back onion).
    case S::direct_type: {
        auto it = direct_.upper_bound(c.rdi);
        if (it == direct_.begin() || std::prev(it)->first + std::prev(it)->second <= c.rdi) return kernel_error(noent);
        --it;
        if ((c.rsi && !put(c.rsi, 0, 4)) || (c.rdx && !write_pointer(c.rdx, it->first)) ||
            (c.rcx && !write_pointer(c.rcx, it->first + it->second))) return kernel_error(fault);
        return 0;
    }
    // QueryMemoryProtection(address, void** start, void** end, s32* protection).
    case S::query_protection: {
        uint64_t start = 0, end = 0;
        uint32_t protection = 0;
        if (!dynamic_->query(c.rdi, false, start, end, protection)) return kernel_error(access);
        if ((c.rsi && !write_pointer(c.rsi, start)) || (c.rdx && !write_pointer(c.rdx, end)) ||
            (c.rcx && !put(c.rcx, protection, 4))) return kernel_error(fault);
        return 0;
    }
    // sceKernelReleaseDirectMemory(start, length): whole allocations in the range.
    case S::direct_release: {
        if (!aligned(c.rdi) || !c.rsi || !aligned(c.rsi)) return kernel_error(inval);
        // Only [low, high) is released: the parts of a block outside it stay
        // allocated (CoD gives back 4 MiB of a 2 GiB block and maps the rest).
        if (c.rsi > UINT64_MAX - c.rdi) return kernel_error(inval);
        const uint64_t low = c.rdi, high = c.rdi + c.rsi;
        bool released = false;
        auto it = direct_.upper_bound(low);
        if (it != direct_.begin()) --it;
        while (it != direct_.end() && it->first < high) {
            const uint64_t start = it->first, end = start + it->second;
            if (end <= low) { ++it; continue; }
            it = direct_.erase(it);
            if (start < low) direct_[start] = low - start;
            if (end > high) it = direct_.emplace(high, end - high).first;
            released = true;
        }
        return released ? 0 : kernel_error(noent);
    }
    // sceKernelMapDirectMemory(void** address, length, protection, flags, physical, alignment):
    // the physical range must be allocated; *address is a hint, or exact with MAP_FIXED.
    case S::direct_map: {
        uint64_t hint = 0;
        uint32_t protection = 0;
        if (!read_pointer(c.rdi, hint)) return kernel_error(fault);
        if (!c.rsi || !aligned(c.rsi) || !aligned(c.r8) || !cpu(c.rdx, protection)) return kernel_error(inval);
        // Every byte of [physical, physical + length) is allocated, possibly
        // by several adjacent allocations (CoD maps runs of its pool's pages).
        if (c.rsi > UINT64_MAX - c.r8) return kernel_error(inval);
        auto owner = direct_.upper_bound(c.r8);
        if (owner == direct_.begin()) return kernel_error(inval);
        --owner;
        const uint64_t offset = c.r8 - owner->first;
        if (offset >= owner->second) return kernel_error(inval);
        auto next = owner;
        for (uint64_t covered = owner->first + owner->second; covered < c.r8 + c.rsi;) {
            if (++next == direct_.end() || next->first != covered) return kernel_error(inval);
            covered += next->second;
        }
        uint64_t mapped = 0;
        const Error e = dynamic_->place(hint, c.rsi, std::max<uint64_t>(c.r9, page), protection, (c.rcx & 0x10) != 0, mapped);
        if (e) {
            // Diagnostic only: preserve the guest-visible error and memory state.
            // A failed 2 GiB mapping may be a host VA-space constraint rather
            // than a missing PS4 direct-memory allocation.
            std::fprintf(stderr,
                "[MaxPS4 direct_map] place failed: error=%d hint=0x%llx length=0x%llx "
                "physical=0x%llx owner=0x%llx owner_size=0x%llx offset=0x%llx "
                "alignment=0x%llx protection=0x%x flags=0x%llx fixed=%d\n",
                int(e), static_cast<unsigned long long>(hint),
                static_cast<unsigned long long>(c.rsi),
                static_cast<unsigned long long>(c.r8),
                static_cast<unsigned long long>(owner->first),
                static_cast<unsigned long long>(owner->second),
                static_cast<unsigned long long>(offset),
                static_cast<unsigned long long>(std::max<uint64_t>(c.r9, page)),
                protection, static_cast<unsigned long long>(c.rcx),
                (c.rcx & 0x10) != 0);
            return kernel_error(e);
        }
        dynamic_->set_direct(mapped, c.r8);
        return write_pointer(c.rdi, mapped) ? 0 : (dynamic_->unmap(mapped, c.rsi), kernel_error(fault));
    }
    // sceKernelMapNamedFlexibleMemory(void** address, length, protection, flags, name).
    case S::flexible_map: {
        uint64_t hint = 0;
        uint32_t protection = 0;
        char name[32];
        if (!read_pointer(c.rdi, hint)) return kernel_error(fault);
        if (!c.r8 || !memory_.read_cstring(c.r8, name, sizeof(name))) return kernel_error(fault);
        if (!c.rsi || !aligned(c.rsi) || !cpu(c.rdx, protection)) return kernel_error(inval);
        uint64_t mapped = 0;
        const Error e = dynamic_->place(hint, c.rsi, page, protection, (c.rcx & 0x10) != 0, mapped);
        if (e) return kernel_error(e);
        return write_pointer(c.rdi, mapped) ? 0 : (dynamic_->unmap(mapped, c.rsi), kernel_error(fault));
    }
    // mmap(address, length, protection, flags, fd, offset): anonymous mappings only.
    case S::posix_mmap: {
        uint32_t protection = 0;
        if (!c.rsi || !cpu(c.rdx, protection)) return kernel_error(inval);
        if (!(c.rcx & 0x1000) || signed32(c.r8) != -1) return kernel_error(nosys);
        uint64_t mapped = 0;
        const Error e = dynamic_->place(c.rdi, c.rsi, page, protection, (c.rcx & 0x10) != 0, mapped);
        return e ? kernel_error(e) : int64_t(mapped);
    }
    default: return kernel_error(nosys);
    }
}
int64_t PS4Libkernel::change_registers(PS4KernelService service, const PS4KernelCall& c, uint64_t thread,
                                       PS4FiberRegisters& registers, uint64_t exit, bool& switched) {
    using S = PS4KernelService;
    switched = false;
    switch (service) {
    // pthread_cleanup_pop(execute): the last handler comes off; to run it,
    // the thunk's RET goes to the routine (pushed below the caller's return
    // address, where RSP is) with the argument in RDI, and the routine's own
    // RET goes back to the caller. Nothing to pop: nothing happens.
    case S::cleanup_pop: {
        std::pair<uint64_t, uint64_t> handler{};
        {
            std::lock_guard<std::mutex> guard(cleanups_lock_);
            auto found = cleanups_.find(thread);
            if (found == cleanups_.end() || found->second.empty()) return 0;
            handler = found->second.back();
            found->second.pop_back();
            if (found->second.empty()) cleanups_.erase(found);
        }
        if (!uint32_t(c.rdi) || !handler.first || registers.rsp < 8) return 0;
        uint8_t wire[8];
        put_le(wire, 0, handler.first, 8);
        if (!memory_.write(registers.rsp - 8, wire, sizeof wire)) return 0;
        registers.rsp -= 8;
        registers.rdi = handler.second;
        switched = true;
        return 0;
    }
    case S::fiber_run: return fibers_.run(thread, c.rdi, 0, 0, c.rsi, c.rdx, registers, exit, switched);
    case S::fiber_attach_run: return fibers_.run(thread, c.rdi, c.rsi, c.rdx, c.rcx, c.r8, registers, exit, switched);
    case S::fiber_switch: return fibers_.switch_to(thread, c.rdi, 0, 0, c.rsi, c.rdx, registers, exit, switched);
    case S::fiber_attach_switch: return fibers_.switch_to(thread, c.rdi, c.rsi, c.rdx, c.rcx, c.r8, registers, exit, switched);
    case S::fiber_return: return fibers_.return_to_thread(thread, c.rdi, c.rsi, registers, switched);
    default: return kernel_error(nosys);
    }
}
bool PS4Libkernel::initialize_data(PS4KernelService service, uint64_t address, uint64_t size) {
    switch (service) {
    case PS4KernelService::stack_chk_guard: {
        std::random_device random;
        const uint64_t guard = (uint64_t(random()) << 32) | random();
        uint8_t wire[8];
        put_le(wire, 0, guard, 8);
        return size >= 8 && memory_.write(address, wire, 8);
    }
    case PS4KernelService::progname: {
        // char* __progname, pointing at the name stored right after it.
        static constexpr char name[] = "eboot.bin";
        uint8_t wire[8];
        put_le(wire, 0, address + 16, 8);
        return size >= 16 + sizeof(name) && memory_.write(address, wire, 8) &&
            memory_.write(address + 16, name, sizeof(name));
    }
    case PS4KernelService::errno_table:
        errno_table_ = address;
        errno_table_size_ = size;
        return true;
    default: return false;
    }
}
int64_t PS4Libkernel::invoke_service(PS4KernelService service, const PS4KernelCall& c, uint64_t thread) {
    // Thread services use only PS4Threads (its own lock): a thread blocked in
    // a lock or a wait must not hold up the thread that would release it.
    switch (service) {
    case PS4KernelService::thread_self: return threads_.known(thread) ? int64_t(thread) : kernel_error(inval);
    case PS4KernelService::mutex_init:
        return threads_.known(thread) ? kernel_error(threads_.init(c.rdi, c.rsi, c.rdx)) : kernel_error(inval);
    case PS4KernelService::mutex_trylock: return kernel_error(threads_.trylock(c.rdi, thread));
    case PS4KernelService::mutex_lock: return kernel_error(threads_.lock(c.rdi, thread));
    case PS4KernelService::mutex_unlock: return kernel_error(threads_.unlock(c.rdi, thread));
    case PS4KernelService::mutex_destroy:
        return threads_.known(thread) ? kernel_error(threads_.destroy(c.rdi)) : kernel_error(inval);
    case PS4KernelService::cond_init:
        return threads_.known(thread) ? kernel_error(threads_.cond_init(c.rdi, c.rsi, c.rdx)) : kernel_error(inval);
    case PS4KernelService::cond_destroy:
        return threads_.known(thread) ? kernel_error(threads_.cond_destroy(c.rdi)) : kernel_error(inval);
    case PS4KernelService::cond_wait: return kernel_error(threads_.cond_wait(c.rdi, c.rsi, thread, false, 0));
    // scePthreadCondTimedwait(cond, mutex, usec): a relative timeout.
    case PS4KernelService::cond_timedwait: return kernel_error(threads_.cond_wait(c.rdi, c.rsi, thread, true, c.rdx));
    case PS4KernelService::cond_reltimedwait: return kernel_error(threads_.cond_wait(c.rdi, c.rsi, thread, true, c.rdx));
    case PS4KernelService::cond_signal:
    case PS4KernelService::cond_broadcast:
        return threads_.known(thread) ?
            kernel_error(threads_.cond_signal(c.rdi, service == PS4KernelService::cond_broadcast)) : kernel_error(inval);
    case PS4KernelService::attr_init: return kernel_error(threads_.attr_init(c.rdi));
    case PS4KernelService::attr_destroy: return kernel_error(threads_.attr_destroy(c.rdi));
    case PS4KernelService::attr_set_detach: return kernel_error(threads_.attr_set_detach(c.rdi, c.rsi));
    case PS4KernelService::attr_get_detach: return kernel_error(threads_.attr_get_detach(c.rdi, c.rsi));
    case PS4KernelService::attr_set_stack: return kernel_error(threads_.attr_set_stack(c.rdi, c.rsi));
    case PS4KernelService::attr_get_stack: return kernel_error(threads_.attr_get_stack(c.rdi, c.rsi));
    case PS4KernelService::attr_accept: return kernel_error(threads_.attr_accept(c.rdi));
    case PS4KernelService::mutexattr_init: return kernel_error(threads_.mutexattr_init(c.rdi));
    case PS4KernelService::mutexattr_destroy: return kernel_error(threads_.mutexattr_destroy(c.rdi));
    case PS4KernelService::mutexattr_settype: return kernel_error(threads_.mutexattr_settype(c.rdi, c.rsi));
    case PS4KernelService::mutexattr_gettype: return kernel_error(threads_.mutexattr_gettype(c.rdi, c.rsi));
    case PS4KernelService::mutexattr_accept: return kernel_error(threads_.mutexattr_accept(c.rdi));
    default: break;
    }
    std::lock_guard<std::mutex> guard(lock_);
    try {
        if (!threads_.known(thread)) return kernel_error(inval);
        switch (service) {
        case PS4KernelService::open: return open(c);
        case PS4KernelService::read: return read(c);
        // readv/writev: each buffer in turn, until one is short; an error
        // after some bytes moved returns those bytes.
        // preadv/pwritev: the same at an offset that moves past each buffer.
        case PS4KernelService::readv: case PS4KernelService::writev:
        case PS4KernelService::preadv: case PS4KernelService::pwritev: {
            if (c.rdx > 1024) return kernel_error(inval);
            const bool positioned = service == PS4KernelService::preadv || service == PS4KernelService::pwritev;
            if (positioned && signed64(c.rcx) < 0) return kernel_error(inval);
            int64_t total = 0;
            for (uint64_t i = 0; i < c.rdx; ++i) {
                uint8_t vec[16];
                if (!memory_.read(c.rsi + 16 * i, vec, sizeof(vec))) return total ? total : kernel_error(fault);
                PS4KernelCall one = c;
                one.rsi = get_le(vec, 8); one.rdx = get_le(vec + 8, 8);
                one.rcx = c.rcx + uint64_t(total);
                if (!one.rdx) continue;
                const int64_t moved = service == PS4KernelService::readv ? read(one)
                    : service == PS4KernelService::writev ? file_service(PS4KernelService::write, one)
                    : file_service(service == PS4KernelService::preadv ? PS4KernelService::pread : PS4KernelService::pwrite, one);
                if (moved < 0) return total ? total : moved;
                total += moved;
                if (uint64_t(moved) < one.rdx) break;
            }
            return total;
        }
        case PS4KernelService::close: return close(signed32(c.rdi));
        case PS4KernelService::lseek: return lseek(c);
        case PS4KernelService::stat: return stat(c, false);
        case PS4KernelService::fstat: return stat(c, true);
        case PS4KernelService::mmap: return mmap(c);
        case PS4KernelService::munmap: return kernel_error(dynamic_ ? dynamic_->unmap(c.rdi, c.rsi) : nosys);
        case PS4KernelService::mprotect: return kernel_error(dynamic_ ? dynamic_->protect(c.rdi, c.rsi, uint32_t(c.rdx)) : nosys);
        case PS4KernelService::clock_gettime: return clock(c, false);
        case PS4KernelService::clock_getres: return clock(c, true);
        case PS4KernelService::gettimeofday: return gettimeofday(c.rdi);
        case PS4KernelService::process_time: {
            const uint64_t now = monotonic_us();
            return now >= started_us_ ? int64_t(now - started_us_) : 0;
        }
        default: return kernel_error(nosys);
        }
    } catch (const std::bad_alloc&) { return kernel_error(nomem); }
}
} // namespace maxps4
extern "C" uint32_t maxps4_ps4_resolve_libkernel(const char* symbol, const char* library,
                                               const char* module, uint32_t version) {
    if (!symbol || !library || !module) return 0;
    return uint32_t(maxps4::resolve_libkernel(symbol, library, module, version));
}
