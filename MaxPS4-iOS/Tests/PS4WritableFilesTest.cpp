#include "../Native/maxps4_ps4_libkernel.h"
#include "../Native/maxps4_ps4_http_uri.h"
#include "GuestELFFixture.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

using namespace maxps4;
using namespace maxps4::ps4;
using S = PS4KernelService;

int main() {
    GuestELF image;
    auto elf = guest_test::elf(40, 2, true);
    guest_test::put(elf, 8192, 160, 8);
    assert(image.load(elf.data(), elf.size(), 6) == 0);
    PS4GuestMemory memory(image);
    PS4Libkernel kernel(memory);
    auto path = [&](const char* value, uint64_t address = 0x10000) {
        assert(memory.write(address, value, std::strlen(value) + 1));
        return address;
    };
    auto call = [&](S service, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0) {
        return kernel.invoke(service, {a, b, c, d});
    };
    char root[] = "/tmp/maxps4-writable-XXXXXX";
    assert(::mkdtemp(root));
    const std::string base(root);
    assert(call(S::open, path("/savedata0/save"), 0x202) == kernel_error(noent));
    assert(kernel.mount("/unknown", root) == kernel_error(inval));
    assert(kernel.mount(nullptr, root) == kernel_error(inval));
    assert(kernel.mount("/savedata0", root) == 0);
    assert(kernel.mount("/download0", root) == 0);
    assert(kernel.mount("/temp0", root) == 0);
    assert(kernel.mount_app0(root) == 0);
    assert(call(S::open, path("/app0/save"), 0x202) == kernel_error(rofs));
    for (const char* invalid : {"/savedata0/../save", "/savedata0//../save", "/savedata0/save/"})
        assert(call(S::open, path(invalid), 0x202) == kernel_error(inval));
    assert(call(S::open, path("/savedata0/save"), 0x206) == kernel_error(notsup));
    const auto fd = call(S::open, path("/savedata0/save"), 0xa02); // RDWR | CREAT | EXCL.
    assert(fd == 3);
    assert(call(S::open, 0x10000, 0xa02) == kernel_error(exist));
    assert(memory.write(0x11000, "abcdef", 6));
    assert(call(S::write, fd, 0x11000, 6) == 6);
    assert(call(S::write, fd, 0x11fff, 4) == kernel_error(fault));
    assert(call(S::write, fd, 0x11000, UINT64_MAX) == kernel_error(inval));
    assert(call(S::lseek, fd, 0, 1) == 6);
    assert(call(S::pread, fd, 0x11100, 3, 1) == 3);
    char bytes[8]{};
    assert(memory.read(0x11100, bytes, 3) && std::memcmp(bytes, "bcd", 3) == 0);
    assert(call(S::pwrite, fd, 0x11000, 2, 2) == 2);
    assert(call(S::lseek, fd, 0, 1) == 6); // Positioned I/O preserves the offset.
    assert(call(S::pread, fd, 0x11100, 6, 0) == 6);
    assert(memory.read(0x11100, bytes, 6) && std::memcmp(bytes, "ababef", 6) == 0);
    // writev and readv: the buffers in turn, a short read ends the list.
    {
        auto iovecs = [&](std::initializer_list<std::pair<uint64_t, uint64_t>> list) {
            uint64_t at = 0x11400;
            for (auto [base, length] : list) {
                uint8_t vec[16]; put_le(vec, 0, base, 8); put_le(vec, 8, length, 8);
                assert(memory.write(at, vec, 16)); at += 16;
            }
        };
        iovecs({{0x11000, 2}, {0x11000, 0}, {0x11004, 2}});
        assert(call(S::writev, fd, 0x11400, 3) == 4 && call(S::lseek, fd, 0, 0) == 0);
        iovecs({{0x11200, 3}, {0x11300, 20}, {0x11200, 1}});
        assert(call(S::readv, fd, 0x11400, 3) == 10);
        char got[8]{};
        assert(memory.read(0x11200, got, 3) && std::memcmp(got, "aba", 3) == 0);
        assert(memory.read(0x11300, got, 7) && std::memcmp(got, "befabef", 7) == 0);
        assert(call(S::readv, fd, 0x11400, 1025) == kernel_error(inval));
        assert(call(S::ftruncate, fd, 6) == 0 && call(S::lseek, fd, 6, 0) == 6);
        assert(call(S::sysconf, 47) == 16384 && call(S::sysconf, 9999) == kernel_error(inval));
        assert(resolve_libkernel("VAzswvTOCzI", "libScePosix", "libScePosix", 1) == S::unlink);
        assert(resolve_libkernel("8XGijEoThE0", "libSceVideoOut", "libSceVideoOut", 1) == S::video_resolution);
        assert(resolve_libkernel("Ek+VR4lcJQI", "libSceVideoOut", "libSceVideoOut", 1) == S::video_add_vblank);
        assert(resolve_libkernel("d1AjT2uZJn0", "libSceVideoOut", "libSceVideoOut", 1) == S::video_vblank_status);
        assert(resolve_libkernel("6c3rCVE-fTU", "libkernel", "libkernel", 1) == S::open);
        // preadv and pwritev: from the offset on, buffer after buffer; the file offset stays.
        iovecs({{0x11200, 2}, {0x11300, 3}});
        assert(call(S::preadv, fd, 0x11400, 2, 1) == 5);
        assert(memory.read(0x11200, got, 2) && std::memcmp(got, "ba", 2) == 0);
        assert(memory.read(0x11300, got, 3) && std::memcmp(got, "bef", 3) == 0);
        iovecs({{0x11000, 1}, {0x11002, 1}});
        assert(call(S::pwritev, fd, 0x11400, 2, 0) == 2 && call(S::lseek, fd, 0, 1) == 6);
        assert(call(S::pread, fd, 0x11200, 6, 0) == 6 && memory.read(0x11200, got, 6) && std::memcmp(got, "acabef", 6) == 0);
        assert(call(S::pwrite, fd, 0x11000, 2, 0) == 2); // "ababef" again
        assert(call(S::preadv, fd, 0x11400, 2, uint64_t(-1)) == kernel_error(inval));
    }
    // Signal sets and masks: no signal is ever delivered, the calls keep their outputs right.
    {
        auto word = [&](uint64_t address) { uint8_t w[4]{}; assert(memory.read(address, w, 4)); return get_le(w, 4); };
        assert(memory.write(0x11e00, "0123456789abcdef", 16));
        assert(call(S::sigset_empty, 0x11e00) == 0 && word(0x11e00) == 0 && word(0x11e0c) == 0);
        assert(call(S::sigset_add, 0x11e00, 2) == 0 && call(S::sigset_add, 0x11e00, 128) == 0);
        assert(word(0x11e00) == 2 && word(0x11e0c) == 0x80000000U);
        assert(call(S::sigset_member, 0x11e00, 2) == 1 && call(S::sigset_member, 0x11e00, 3) == 0);
        assert(call(S::sigset_del, 0x11e00, 2) == 0 && call(S::sigset_member, 0x11e00, 2) == 0);
        assert(call(S::sigset_add, 0x11e00, 0) == kernel_error(inval) && call(S::sigset_member, 0x11e00, 129) == kernel_error(inval));
        assert(memory.write(0x11e20, "0123456789abcdef0123456789abcdef", 32));
        assert(call(S::sig_mask, 1, 0x11e00, 0x11e20) == 0 && word(0x11e20) == 0 && word(0x11e2c) == 0);
        assert(call(S::sig_mask, 7, 0x11e00, 0) == kernel_error(inval) && call(S::sig_mask, 7, 0, 0) == 0);
        assert(memory.write(0x11e20, "0123456789abcdef0123456789abcdef", 32));
        assert(call(S::sig_action, 11, 0, 0x11e20) == 0 && word(0x11e20) == 0 && word(0x11e3c) == 0);
        assert(call(S::sig_action, 9, 0, 0x11e20) == kernel_error(inval) && call(S::sig_action, 0, 0, 0) == kernel_error(inval));
        assert(call(S::sig_altstack, 0, 0x11e20) == 0 && word(0x11e30) == 4); // SS_DISABLE
        // Thread and attribute calls: affinity, old cancel state.
        assert(call(S::affinity_np, 0, 16, 0x11e20) == 0 && word(0x11e20) == 0x7f && word(0x11e2c) == 0);
        assert(call(S::affinity_np, 0, 0, 0x11e20) == kernel_error(inval));
        assert(memory.write(0x11e40, "xxxx", 4) && call(S::optional_zero, 1, 0x11e40) == 0 && word(0x11e40) == 0);
        assert(call(S::optional_zero, 1, 0) == 0);
        // sceKernelError, Gettimezone, GetOpenPsId, GetAllowedSdkVersionOnSystem.
        assert(call(S::kernel_error_code, 0) == 0 && call(S::kernel_error_code, 5) == signed32(0x80020005U));
        assert(memory.write(0x11e40, "xxxxxxxx", 8) && call(S::kernel_timezone, 0x11e40) == 0 && word(0x11e40) == 0 && word(0x11e44) == 0);
        assert(call(S::open_psid, 0x11e40) == 0 && word(0x11e40) == 0x04030201U && word(0x11e4c) == 0x100f0e0dU);
        assert(call(S::allowed_sdk, 0x11e40) == 0 && word(0x11e40) == 0x09008fffU && call(S::allowed_sdk, 0) == kernel_error(inval));
        // Aliases of services already bound.
        assert(resolve_libkernel("aPcyptbOiZs", "libkernel", "libkernel", 1) == S::sig_mask); // sigprocmask
        assert(resolve_libkernel("Jmi+9w9u0E4", "libScePosix", "libScePosix", 1) == S::thread_create); // pthread_create_name_np
        assert(resolve_libkernel("4SbrhCozqQU", "libScePosix", "libScePosix", 1) == S::psem_timedwait); // sem_reltimedwait_np
        assert(resolve_libkernel("o69RpYO-Mu0", "libkernel", "libkernel", 1) == S::cond_broadcast); // scePthreadCondSignalto
        assert(resolve_libkernel("kc+LEEIYakc", "libkernel", "libkernel", 1) == S::flexible_map); // MapNamedSystemFlexibleMemory
        assert(resolve_libkernel("n1-v6FgU7MQ", "libkernel", "libkernel", 1) == S::flexible_available); // ConfiguredFlexibleMemorySize
        assert(resolve_libkernel("ZzzC3ZGVAkc", "libkernel", "libkernel", 1) == S::module_list); // GetModuleList2
    }
    // AIO reads complete at submission: the result holds the size, state 3 (completed).
    {
        uint8_t request[40]{};
        put_le(request, 0, 1, 8); put_le(request, 8, 4, 8); put_le(request, 16, 0x11180, 8);
        put_le(request, 24, 0x11440, 8); put_le(request, 32, uint64_t(fd), 4);
        assert(memory.write(0x11400, request, sizeof(request)));
        assert(call(S::aio_read, 0x11400, 1, 0, 0x11460) == 0);
        uint8_t result[12]{}; assert(memory.read(0x11440, result, 12) && get_le(result, 8) == 4 && get_le(result + 8, 4) == 3);
        assert(memory.read(0x11180, bytes, 4) && std::memcmp(bytes, "babe", 4) == 0);
        uint8_t id[4]{}; assert(memory.read(0x11460, id, 4));
        assert(call(S::aio_wait, get_le(id, 4), 0x11468) == 0 && memory.read(0x11468, id, 4) && get_le(id, 4) == 3);
        put_le(request, 32, 99, 4); assert(memory.write(0x11400, request, sizeof(request)));
        assert(call(S::aio_read, 0x11400, 1, 0, 0x11460) == 0); // A bad descriptor aborts that request only.
        assert(memory.read(0x11440, result, 12) && int64_t(get_le(result, 8)) == kernel_error(badf) && get_le(result + 8, 4) == 4);
        assert(call(S::aio_read, 0x11400, 1, 0, 0) == kernel_error(fault));
        // Two requests at once (SubmitReadCommandsMultiple): an id each; their states all done.
        put_le(request, 32, uint64_t(fd), 4); assert(memory.write(0x11300, request, sizeof(request)) && memory.write(0x11328, request, sizeof(request)));
        assert(call(S::aio_read_multiple, 0x11300, 2, 0, 0x11470) == 0);
        uint8_t ids[8]{}; assert(memory.read(0x11470, ids, 8) && get_le(ids, 4) != get_le(ids + 4, 4));
        uint8_t states[8]{0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        assert(memory.write(0x11478, states, 8) && call(S::aio_states, 0x11470, 2, 0x11478) == 0);
        assert(memory.read(0x11478, states, 8) && get_le(states, 4) == 3 && get_le(states + 4, 4) == 3);
    }
    assert(call(S::pread, fd, 0x11100, 1, UINT64_MAX) == kernel_error(inval));
    assert(call(S::pwrite, fd, 0x11000, 1, UINT64_MAX) == kernel_error(inval));
    assert(call(S::pread, fd, 0x11fff, 4, 0) == kernel_error(fault));
    assert(call(S::fsync, fd) == 0);
    assert(call(S::ftruncate, fd, UINT64_MAX) == kernel_error(inval));
    assert(call(S::ftruncate, fd, 3) == 0);
    assert(call(S::close, fd) == 0);
    assert(call(S::write, fd, 0x11000, 1) == kernel_error(badf));
    assert(call(S::fsync, fd) == kernel_error(badf));
    const auto readonly = call(S::open, path("/savedata0/save"));
    assert(readonly == 3);
    assert(call(S::write, readonly, 0x11000, 1) == kernel_error(badf));
    assert(call(S::ftruncate, readonly, 0) == kernel_error(badf));
    assert(call(S::fstat, readonly, 0x11200) == 0);
    uint8_t stat[PS4Libkernel::stat_size];
    assert(memory.read(0x11200, stat, sizeof(stat)));
    assert(get_le(stat + 72, 8) == 3 && (get_le(stat + 8, 2) & 0200));
    assert(call(S::close, readonly) == 0);
    const auto append = call(S::open, 0x10000, 9); // WRONLY | APPEND.
    assert(append == 3 && call(S::lseek, append, 0) == 0);
    assert(call(S::write, append, 0x11000, 2) == 2);
    assert(call(S::lseek, append, 0, 2) == 5);
    assert(call(S::read, append, 0x11100, 1) == kernel_error(badf));
    assert(call(S::close, append) == 0);
    assert(call(S::truncate, path("/savedata0/save"), 2) == 0);
    assert(call(S::truncate, path("/app0/save"), 0) == kernel_error(rofs));
    assert(call(S::rename, path("/savedata0/save"), path("/download0/save", 0x10100)) == kernel_error(xdev));
    assert(call(S::mkdir, path("/savedata0/sub"), 0700) == 0);
    assert(call(S::mkdir, 0x10000, 0700) == kernel_error(exist));
    assert(call(S::rename, path("/savedata0/save"), path("/savedata0/sub/renamed", 0x10100)) == 0);
    assert(call(S::rmdir, path("/savedata0/sub")) == kernel_error(notempty));
    assert(call(S::unlink, path("/savedata0/sub/renamed")) == 0);
    assert(call(S::rmdir, path("/savedata0/sub")) == 0);
    assert(call(S::rmdir, path("/savedata0")) == kernel_error(busy));
    // A guest path cannot follow a link into another host directory.
    assert(::symlink("/tmp", (base + "/escape").c_str()) == 0);
    assert(call(S::open, path("/savedata0/escape")) == kernel_error(loop));
    assert(call(S::open, path("/savedata0/escape/outside"), 0x202) < 0);
    assert(call(S::mkdir, path("/savedata0/escape/outside"), 0700) < 0);
    assert(::unlink((base + "/escape").c_str()) == 0);
    // Force several dirent blocks and validate their wire layout and offsets.
    std::set<std::string> expected{".", ".."}, actual;
    for (unsigned i = 0; i < 60; ++i) {
        const std::string name = "entry-" + std::to_string(i);
        expected.insert(name);
        assert(::mkdir((base + "/" + name).c_str(), 0700) == 0);
    }
    const auto directory = call(S::open, path("/savedata0/"), 0x20000);
    assert(directory == 3);
    assert(call(S::getdirentries, directory, 0x11000, 511) == kernel_error(inval));
    assert(call(S::getdirentries, directory, 0x11000, UINT64_MAX) == kernel_error(inval));
    assert(call(S::getdirentries, directory, 0x11fff, 512) == kernel_error(fault));
    assert(call(S::getdirentries, directory, 0x11000, 512, 0x11fff) == kernel_error(fault));
    assert(call(S::lseek, directory, 0, 1) == 0);
    uint64_t position = 0;
    for (;;) {
        const auto count = call(S::getdirentries, directory, 0x11000, 512, 0x11300);
        assert(count == 0 || count == 512);
        uint8_t offset[8];
        assert(memory.read(0x11300, offset, 8) && get_le(offset, 8) == position);
        if (!count) break;
        uint8_t block[512];
        assert(memory.read(0x11000, block, sizeof(block)));
        size_t cursor = 0;
        while (cursor < sizeof(block)) {
            const auto size = get_le(block + cursor + 4, 2);
            const auto length = block[cursor + 7];
            assert(size >= 8U + length + 1U && size % 4 == 0 && cursor + size <= sizeof(block));
            assert(block[cursor + 6] == 4 && block[cursor + 8 + length] == 0);
            assert(actual.insert(std::string(reinterpret_cast<char*>(block + cursor + 8), length)).second);
            cursor += size;
        }
        position += 512;
    }
    assert(position > 512 && actual == expected);
    assert(call(S::lseek, directory, 1) == kernel_error(inval));
    assert(call(S::lseek, directory, uint64_t(INT64_MAX), 1) == kernel_error(overflow));
    assert(call(S::lseek, directory, 0) == 0);
    assert(call(S::getdirentries, directory, 0x11000, 512) == 512);
    assert(kernel.mount("/savedata0", "/path/that/does/not/exist") == kernel_error(noent));
    assert(call(S::lseek, directory, 0, 1) == 512);
    assert(kernel.mount("/savedata0", root) == 0);
    assert(call(S::close, directory) == kernel_error(badf));
    assert(resolve_libkernel("4wSze92BhLI", "libkernel", "libkernel", 1) == S::write);
    assert(resolve_libkernel("taRWhTJFTgE", "libkernel", "libkernel", 1) == S::getdirentries);
    assert(resolve_libkernel("write", "libkernel", "libkernel", 1) == S::write);
    assert(call(S::write, 1, UINT64_MAX, 0) == 0);
    assert(call(S::write, 2, UINT64_MAX, 0) == 0);
    kernel.reset();
    assert(call(S::open, path("/savedata0")) == kernel_error(noent));
    for (const auto& name : expected)
        if (name != "." && name != "..") assert(::rmdir((base + "/" + name).c_str()) == 0);
    assert(::rmdir(root) == 0);
    // sceSaveDataMount2 mounts <save root>/<dirName> at /savedata0, keeping
    // the game's other descriptors open.
    char saves[] = "/tmp/maxps4-saves-XXXXXX";
    assert(::mkdtemp(saves));
    const std::string game = std::string(saves) + "/game";
    { const int host = ::open(game.c_str(), O_CREAT | O_WRONLY, 0644); assert(host >= 0); ::close(host); }
    assert(kernel.mount_app0(saves) == 0);
    const auto app = call(S::open, path("/app0/game"), 0);
    assert(app >= 0);
    auto put = [&](uint64_t address, uint64_t value, size_t width) {
        uint8_t wire[8]; put_le(wire, 0, value, width); assert(memory.write(address, wire, width));
    };
    auto mount = [&](uint32_t mode) {
        uint8_t zero[96]{}; assert(memory.write(0x11400, zero, sizeof(zero)));
        put(0x11400, 1, 4); put(0x11408, path("SAVEDATA00", 0x11500), 8); put(0x11418, mode, 4);
        return call(S::save_mount2, 0x11400, 0x11600);
    };
    const int64_t not_found = signed32(0x809f0008U);
    assert(call(S::save_init) == 0 && mount(0x22) == not_found); // No save root yet.
    assert(kernel.set_savedata_root(saves) == 0);
    assert(mount(0x2) == not_found);
    assert(mount(0x22) == 0); // RDWR | CREATE2: created.
    char point[16]{};
    assert(memory.read(0x11600, point, sizeof(point)) && !std::strcmp(point, "/savedata0"));
    uint8_t status[4]{}; assert(memory.read(0x11600 + 28, status, 4) && get_le(status, 4) == 1);
    assert(mount(0x22) == signed32(0x809f0003U)); // Already mounted.
    const auto file = call(S::open, path("/savedata0/data"), 0x202);
    assert(file >= 0 && call(S::close, file) == 0);
    assert(::access((std::string(saves) + "/SAVEDATA00/data").c_str(), F_OK) == 0);
    assert(call(S::save_umount, path("/savedata0", 0x11700)) == 0);
    assert(call(S::save_umount, 0x11700) == signed32(0x809f0004U));
    assert(call(S::open, path("/savedata0/data")) == kernel_error(noent));
    assert(mount(0x2) == 0 && memory.read(0x11600 + 28, status, 4) && get_le(status, 4) == 0);
    assert(mount(0x4) != 0 && call(S::save_term) == 0 && mount(0x4) == signed32(0x809f0007U));
    assert(call(S::close, app) == 0); // Untouched by the save mounts.
    assert(call(S::save_dialog_init) == 0 && call(S::save_dialog_update) == 1);
    assert(call(S::save_dialog_result, 0x11800) == signed32(0x80b80008U));
    assert(call(S::save_dialog_open, 0x11800) == 0 && call(S::save_dialog_update) == 3);
    assert(call(S::save_dialog_result, 0x11800) == 0 && memory.read(0x11808, status, 4) && get_le(status, 4) == 1);
    assert(call(S::save_dialog_term) == 0);
    assert(resolve_libkernel("0z45PIH+SNI", "libSceSaveData", "libSceSaveData", 1) == S::save_mount2);
    kernel.reset();
    assert(::unlink((std::string(saves) + "/SAVEDATA00/data").c_str()) == 0);
    assert(::unlink(game.c_str()) == 0);
    assert(::rmdir((std::string(saves) + "/SAVEDATA00").c_str()) == 0 && ::rmdir(saves) == 0);
    // A game update over /app0: its files first, the game's for the rest.
    char base_dir[] = "/tmp/maxps4-base-XXXXXX", update_dir[] = "/tmp/maxps4-update-XXXXXX";
    assert(::mkdtemp(base_dir) && ::mkdtemp(update_dir));
    auto host_file = [](const std::string& name, const char* text) {
        const int host = ::open(name.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
        assert(host >= 0 && ::write(host, text, std::strlen(text)) == ssize_t(std::strlen(text))); ::close(host);
    };
    host_file(std::string(base_dir) + "/data", "base"); host_file(std::string(base_dir) + "/only", "game");
    host_file(std::string(update_dir) + "/data", "upd!");
    assert(kernel.mount_app0_update(update_dir) == kernel_error(inval)); // No /app0 yet (reset above).
    assert(kernel.mount_app0(base_dir) == 0 && kernel.mount_app0_update(update_dir) == 0);
    auto app0 = [&](const char* name) {
        const auto fd = call(S::open, path(name), 0);
        assert(fd >= 0);
        char text[8]{};
        assert(call(S::read, fd, 0x11000, 4) == 4 && memory.read(0x11000, text, 4) && call(S::close, fd) == 0);
        return std::string(text);
    };
    assert(app0("/app0/data") == "upd!" && app0("/app0/only") == "game");
    assert(call(S::open, path("/app0/data"), 0x202) == kernel_error(rofs));
    assert(kernel.mount_app0(base_dir) == 0 && app0("/app0/data") == "base"); // A remount drops the update.
    kernel.reset();
    for (const auto& name : {std::string(base_dir) + "/data", std::string(base_dir) + "/only", std::string(update_dir) + "/data"})
        assert(::unlink(name.c_str()) == 0);
    assert(::rmdir(base_dir) == 0 && ::rmdir(update_dir) == 0);
    // System services games query at start: language, clock, PSN, content.
    auto value32 = [&](uint64_t address) { uint8_t w[4]{}; assert(memory.read(address, w, 4)); return get_le(w, 4); };
    kernel.set_system_language(2);
    assert(call(S::system_param_int, 1, 0x11900) == 0 && value32(0x11900) == 2);
    uint8_t date[16]{}; // 2026-10-29 12:34:56.000789
    put_le(date, 0, 2026, 2); put_le(date, 2, 10, 2); put_le(date, 4, 29, 2);
    put_le(date, 6, 12, 2); put_le(date, 8, 34, 2); put_le(date, 10, 56, 2); put_le(date, 12, 789, 4);
    assert(memory.write(0x11a00, date, sizeof(date)));
    assert(call(S::rtc_get_tick, 0x11a00, 0x11a20) == 0);
    uint8_t tick[8]{}; assert(memory.read(0x11a20, tick, 8));
    assert(get_le(tick, 8) == 62135596800000000ULL + (20755ULL * 86400 + 12 * 3600 + 34 * 60 + 56) * 1000000 + 789);
    assert(call(S::rtc_set_tick, 0x11a40, 0x11a20) == 0);
    uint8_t back[16]{}; assert(memory.read(0x11a40, back, 16) && !std::memcmp(back, date, 16));
    put_le(date, 2, 13, 2); assert(memory.write(0x11a00, date, sizeof(date)));
    assert(call(S::rtc_get_tick, 0x11a00, 0x11a20) == signed32(0x80b50002U)); // Month 13.
    assert(call(S::rtc_current_tick, 0x11a20) == 0 && call(S::rtc_resolution) == 1000000);
    assert(call(S::np_state, 1, 0x11900) == 0 && value32(0x11900) == 1);
    assert(call(S::np_signed_out, 1, 0x11900) == signed32(0x80550006U));
    assert(call(S::app_param_int, 0, 0x11900) == 0 && value32(0x11900) == 3);
    assert(call(S::app_addcont_list, 0, 0, 0, 0x11900) == 0 && value32(0x11900) == 0);
    // Add-on content: listed as installed, found by its label, mounted at /addcont0.
    char dlc_dir[] = "/tmp/maxps4-dlc-XXXXXX";
    assert(::mkdtemp(dlc_dir));
    host_file(std::string(dlc_dir) + "/extra", "dlc!");
    assert(call(S::app_addcont_list, 0, 0, 0, 0x11900) == 0 && value32(0x11900) == 0);
    assert(kernel.add_addcont("SHORT", dlc_dir) == kernel_error(inval));
    assert(kernel.add_addcont("SONICMANIAPLUS00", dlc_dir) == 0);
    assert(call(S::app_addcont_list, 0, 0, 0, 0x11900) == 0 && value32(0x11900) == 1);
    assert(call(S::app_addcont_list, 0, 0x11b00, 4, 0x11900) == 0 && value32(0x11900) == 1);
    char label[17]{}; assert(memory.read(0x11b00, label, 16) && !std::strcmp(label, "SONICMANIAPLUS00"));
    assert(value32(0x11b00 + 20) == 4); // Installed.
    assert(memory.write(0x11c00, "SONICMANIAPLUS00", 17) && memory.write(0x11c20, "SOMETHINGELSE000", 17));
    assert(call(S::app_addcont_info, 0, 0x11c20, 0x11d00) == signed32(0x80d90005U));
    assert(call(S::app_addcont_info, 0, 0x11c00, 0x11d00) == 0 && value32(0x11d00 + 20) == 4);
    assert(call(S::app_addcont_mount, 0, 0x11c00, 0x11d40) == 0);
    char where[16]{}; assert(memory.read(0x11d40, where, 16) && !std::strcmp(where, "/addcont0"));
    const auto extra = call(S::open, path("/addcont0/extra"), 0);
    assert(extra >= 0 && call(S::read, extra, 0x11000, 4) == 4 && call(S::close, extra) == 0);
    char dlc_text[5]{}; assert(memory.read(0x11000, dlc_text, 4) && !std::strcmp(dlc_text, "dlc!"));
    assert(call(S::app_addcont_unmount, 0x11d40) == 0 && call(S::app_addcont_unmount, 0x11d40) == signed32(0x80d90002U));
    assert(call(S::open, path("/addcont0/extra"), 0) == kernel_error(noent));
    assert(::unlink((std::string(dlc_dir) + "/extra").c_str()) == 0 && ::rmdir(dlc_dir) == 0);
    assert(resolve_libkernel("18B2NS1y9UU", "libSceRtc", "libSceRtc", 1) == S::rtc_current_tick);
    // Loaded modules: LoadStartModule by file name, Dlsym by NID, unwind info.
    assert(ps4_nid("sceGnmSetPsShader350") == "5uFKckiJYRM" && ps4_nid("sceKernelDlsym") == "LwG8g3niqwA");
    // #296: a module prepared from the root of /app0 (MK Legacy Kollection's
    // libretro core) is found by its path, as sce_module ones are. NIDs of the
    // libretro names as the core exports them (checked against the real PRX).
    assert(ps4_nid("retro_api_version") == "vEqjBlzw7nU" && ps4_nid("retro_run") == "ujVffbwB73g");
    kernel.set_modules({{"libc.prx", 0x10000, 0x18000, 0, 0, {}, {}},
                        {"pancake_libretro_ps4.prx", 0x18000, 0x20000, 0, 0, {{ps4_nid("retro_api_version"), 0x18440}}, {}}});
    assert(call(S::module_load_start, path("/app0/pancake_libretro_ps4.prx"), 0, 0, 0) == 2);
    assert(call(S::module_load_start, path("pancake_libretro_ps4.prx"), 0, 0, 0) == 2);        // relative
    assert(call(S::module_load_start, path("/app0/sce_module/libc.prx"), 0, 0, 0) == 1);
    assert(call(S::module_load_start, path("/app0/libmipsaot-absent.prx"), 0, 0, 0) == kernel_error(noent));
    assert(call(S::module_load_start, path("/app0/"), 0, 0, 0) == kernel_error(noent));          // no file name
    assert(memory.write(0x11c40, "retro_api_version", 18) && memory.write(0x11c60, "retro_missing", 14));
    assert(call(S::module_dlsym, 2, 0x11c40, 0x11c80) == 0);
    { uint8_t found[8]{}; assert(memory.read(0x11c80, found, 8) && get_le(found, 8) == 0x18440); }
    assert(call(S::module_dlsym, 2, 0x11c60, 0x11c80) == kernel_error(srch));                  // not exported
    assert(call(S::module_dlsym, 1, 0x11c40, 0x11c80) == kernel_error(srch));                  // other module
    assert(call(S::module_dlsym, 0, 0x11c40, 0x11c80) == kernel_error(srch));                  // null handle
    kernel.set_modules({{"libfoo.prx", 0x10000, 0x20000, 0, 0, {{ps4_nid("fooFunction"), 0x12345}}, {}}});
    assert(call(S::module_load_start, path("/app0/sce_module/LIBFOO.prx"), 0, 0, 0) == 1);
    assert(call(S::module_load_start, path("/app0/sce_module/libbar.prx"), 0, 0, 0) == kernel_error(noent));
    assert(memory.write(0x11c40, "fooFunction", 12) && memory.write(0x11c60, "barFunction", 12));
    assert(call(S::module_dlsym, 1, 0x11c40, 0x11c80) == 0);
    uint8_t address[8]{}; assert(memory.read(0x11c80, address, 8) && get_le(address, 8) == 0x12345);
    assert(call(S::module_dlsym, 1, 0x11c60, 0x11c80) == kernel_error(srch));
    assert(call(S::module_dlsym, 2, 0x11c40, 0x11c80) == kernel_error(srch));
    assert(call(S::module_info_unwind, 0x10800, 0, 0x11e00) == 0);
    char unwind_name[16]{}; assert(memory.read(0x11e08, unwind_name, 11) && !std::strcmp(unwind_name, "libfoo.prx"));
    uint8_t segment[8]{}; assert(memory.read(0x11e00 + 288, segment, 8) && get_le(segment, 8) == 0x10000);
    assert(call(S::module_info_unwind, 0x30000, 0, 0x11e00) == kernel_error(srch));
    // Module info by address (Ex, 0x1a8 bytes: handle at 264) and by handle (0x160).
    assert(call(S::module_info_ex, 0x10800, 0, 0x10400) == 0 && value32(0x10400 + 264) == 1);
    char info_name[16]{}; assert(memory.read(0x10408, info_name, 11) && !std::strcmp(info_name, "libfoo.prx"));
    assert(call(S::module_info, 1, 0x10600) == 0 && value32(0x10600) == 0x160);
    assert(call(S::module_info, 2, 0x10600) == kernel_error(srch));
    // Dialogs finish at once answered OK; networking is never connected.
    assert(call(S::msg_init) == 0 && call(S::msg_status) == 1);
    assert(call(S::msg_result, 0x11c80) == signed32(0x80b80008U));
    assert(call(S::msg_open, 0x11c80) == 0 && call(S::msg_status) == 3);
    assert(call(S::msg_result, 0x11c80) == 0 && value32(0x11c88) == 1);
    assert(call(S::msg_term) == 0 && call(S::msg_status) == 0);
    assert(call(S::error_init) == 0 && call(S::error_open, 0) == 0 && call(S::error_status) == 3 && call(S::error_term) == 0);
    assert(call(S::netctl_state, 0x11900) == 0 && value32(0x11900) == 0);
    // scePadOpenExt: its parameter (not Open's, which must be zero) is not checked.
    {
        const uint8_t param[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        assert(memory.write(0x11980, param, 8) && call(S::pad_init) == 0);
        const auto handle = call(S::pad_open_ext, 1, 0, 0, 0x11980);
        assert(handle > 0 && call(S::pad_close, uint64_t(handle)) == 0);
        assert(resolve_libkernel("WFIiSfXGUq8", "libScePad", "libScePad", 1) == S::pad_open_ext);
        assert(resolve_libkernel("5Wf4q349s+Q", "libScePad", "libScePad", 1) == S::pad_read_state);
        assert(resolve_libkernel("+lxqIKeU9UY", "libSceNetCtl", "libSceNetCtl", 1) == S::netctl_state);
    }
    assert(call(S::netctl_info, 1, 0x11c80) == signed32(0x80412108U));
    assert(call(S::netctl_callback, 0, 0, 0x11900) == 0 && value32(0x11900) == 1);
    assert(call(S::audio_port_state, 1, 0x11c80) == 0 && value32(0x11c80) == (1 | 2 << 16));
    // PlayGo: installed and local; sceRandom fills; no sandbox word without dynamic memory.
    assert(call(S::playgo_open, 0x11900, 0) == 0 && value32(0x11900) == 1);
    uint8_t chunks[4] = {0, 0, 1, 0}; assert(memory.write(0x11c80, chunks, 4));
    assert(call(S::playgo_locus, 1, 0x11c80, 2, 0x11ca0) == 0);
    uint8_t loci[2]{}; assert(memory.read(0x11ca0, loci, 2) && loci[0] == 3 && loci[1] == 3);
    assert(call(S::playgo_todo, 1, 0x11cc0, 4, 0x11900) == 0 && value32(0x11900) == 0);
    assert(call(S::random_number, 0x11cc0, 65) == signed32(0x817c0016U));
    uint8_t zero[32]{}; assert(memory.write(0x11cc0, zero, 32) && call(S::random_number, 0x11cc0, 32) == 0);
    uint8_t random[32]{}; assert(memory.read(0x11cc0, random, 32) && std::memcmp(random, zero, 32) != 0);
    assert(call(S::sandbox_word) == 0);
    // Save data 2: Mount (v1), params, DirNameSearch, delete, save data memory.
    char saves2[] = "/tmp/maxps4-saves2-XXXXXX";
    assert(::mkdtemp(saves2) && kernel.set_savedata_root(saves2) == 0);
    {
        uint8_t request[48]{};
        put_le(request, 16, path("SLOT01", 0x11500), 8); put_le(request, 40, 0x22, 4); // RDWR | CREATE2.
        assert(memory.write(0x11400, request, sizeof(request)) && call(S::save_mount1, 0x11400, 0x11600) == 0);
        assert(memory.write(0x11700, "/savedata0", 11));
        assert(memory.write(0x10400, "Green Hill", 11) && call(S::save_set_param, 0x11700, 1, 0x10400, 128) == 0);
        uint8_t title[16]{};
        assert(kernel.invoke(S::save_get_param, {0x11700, 1, 0x10500, 128, 0x11900}) == 0 && value32(0x11900) == 128);
        assert(memory.read(0x10500, title, 11) && !std::strcmp(reinterpret_cast<char*>(title), "Green Hill"));
        assert(call(S::save_mount_info, 0x11700, 0x11a00) == 0);
        assert(call(S::save_umount2, 0, 0x11700) == 0);
        put_le(request, 16, path("SLOT02", 0x11500), 8);
        assert(memory.write(0x11400, request, sizeof(request)) && call(S::save_mount1, 0x11400, 0x11600) == 0);
        assert(call(S::save_umount, 0x11700) == 0);
        // Search "SLOT%": both, by name, the first's title in its param.
        uint8_t cond[32]{}, result[40]{};
        put_le(cond, 16, path("SLOT%", 0x11500), 8);
        put_le(result, 8, 0x10a00, 8); put_le(result, 16, 4, 4); put_le(result, 24, 0x10b00, 8);
        assert(memory.write(0x11400, cond, sizeof(cond)) && memory.write(0x11440, result, sizeof(result)));
        assert(call(S::save_search, 0x11400, 0x11440) == 0 && value32(0x11440) == 2 && value32(0x11440 + 20) == 2);
        char found[8]{};
        assert(memory.read(0x10a00, found, 7) && !std::strcmp(found, "SLOT01") && memory.read(0x10a20, found, 7) && !std::strcmp(found, "SLOT02"));
        assert(memory.read(0x10b00, title, 11) && !std::strcmp(reinterpret_cast<char*>(title), "Green Hill"));
        // Delete SLOT02, then only SLOT01 is found.
        uint8_t del[24]{};
        put_le(del, 16, path("SLOT02", 0x11500), 8);
        assert(memory.write(0x11480, del, sizeof(del)) && call(S::save_delete, 0x11480) == 0);
        assert(call(S::save_search, 0x11400, 0x11440) == 0 && value32(0x11440) == 1);
        // Save data memory: setup, write, read back.
        assert(call(S::save_memory_setup, 1, 64, 0x11900) == 0);
        uint8_t existed[8]{}; assert(memory.read(0x11900, existed, 8) && get_le(existed, 8) == 0);
        assert(memory.write(0x10400, "memory!", 8) && call(S::save_memory_set, 1, 0x10400, 8, 16) == 0);
        assert(call(S::save_memory_get, 1, 0x10500, 8, 16) == 0);
        char back_text[8]{}; assert(memory.read(0x10500, back_text, 8) && !std::strcmp(back_text, "memory!"));
    }
    kernel.reset();
    std::filesystem::remove_all(saves2);
    // POSIX pthread_* reuse the scePthread services and return errno numbers.
    assert(resolve_libkernel("7H0iTOciTLo", "libkernel", "libkernel", 1) == S::mutex_lock);
    assert(resolve_libkernel("OxhIB8LB-PQ", "libkernel", "libkernel", 1) == S::thread_create);
    assert(pthread_result(0) == 0 && pthread_result(kernel_error(busy)) == 16 && pthread_result(kernel_error(timedout)) == 60);
    assert(pthread_result(42) == 42);
    // libScePosix shares libkernel's POSIX functions; sockets fail (no network).
    assert(resolve_libkernel("bY-PO6JhzhQ", "libScePosix", "libScePosix", 1) == S::close);
    assert(resolve_libkernel("bY-PO6JhzhQ", "libkernel", "libkernel", 1) == S::close);
    assert(resolve_libkernel("TU-d9PfIHPM", "libScePosix", "libScePosix", 1) == S::net_unavailable);
    assert(resolve_libkernel("lbQKqsERhtE", "libSceDiscMap", "libSceDiscMap", 1) == S::discmap_no_bitmap);
    assert(kernel.invoke(S::net_unavailable, {2, 1, 0}, 1, true) == -1);
    assert(call(S::sched_priority_max, 1) == 767 && call(S::sched_priority_min, 3) == 256);
    assert(call(S::sched_priority_max, 0) == kernel_error(inval));
    assert(call(S::sched_param_get, 0, 0x11900, 0x11904) == 0 && value32(0x11900) == 1 && value32(0x11904) == 700);
    assert(call(S::discmap_no_bitmap, 0x10000, 0, 16, 0x11900) == int32_t(0x81100004U));
    const uint8_t ones[12] = {0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff};
    assert(memory.write(0x11900, ones, sizeof(ones)));
    assert(kernel.invoke(S::discmap_flags, {0x10000, 0, 16, 0x11900, 0x11904, 0x11908}) == 0);
    assert(value32(0x11900) == 0 && value32(0x11904) == 0 && value32(0x11908) == 0);
    assert(call(S::video_capability, 1, 0x11900) == 0 && value32(0x11900) == 0);
    // GNM workloads: one stream; begin/end as shadPS4.
    assert(call(S::gnm_workload_stream, 1, 0x11900) == 0 && value32(0x11900) == 1);
    assert(call(S::gnm_workload_stream, 0, 0x11900) == 3);
    assert(call(S::gnm_workload_begin, 1, 0x11900) == 0 && value32(0x11900) == 1 && call(S::gnm_workload_begin, 16, 0x11900) == 1);
    assert(call(S::gnm_workload_end, 1) == 0 && call(S::gnm_workload_end, 0) == 2 && call(S::gnm_workload_end, 16ULL << 56) == 2);
    // Without a graphics backend, a workload submission fails like a plain one.
    assert(call(S::gnm_submit_workload, 1, 1, 0x11900, 0x11910) == call(S::gnm_submit, 1, 0x11900, 0x11910));
    // A compute ring at 0x11c00 (64 dwords) whose WRITE_DATA stores a label:
    // DingDong retires it and moves the read pointer.
    {
        constexpr uint64_t ring = 0x11c00, read_pointer = 0x11d00, label = 0x11d10;
        assert(call(S::gnm_map_compute, 7, 0, ring, 64) == int32_t(0x80d17000U));
        assert(call(S::gnm_map_compute, 1, 0, ring + 4, 64) == int32_t(0x80d17003U));
        assert(call(S::gnm_map_compute, 1, 0, ring, 48) == int32_t(0x80d17002U));
        const int64_t vqid = kernel.invoke(S::gnm_map_compute, {1, 2, ring, 64, read_pointer});
        assert(vqid == 11 && value32(read_pointer) == 0);
        uint8_t packet[20]{};
        put_le(packet, 0, 0xc0033700U, 4); put_le(packet, 4, 5U << 8, 4);
        put_le(packet, 8, label, 4); put_le(packet, 12, 0, 4); put_le(packet, 16, 0xfeedU, 4);
        assert(memory.write(ring, packet, sizeof(packet)) && memory.write(label, "\0\0\0\0", 4));
        assert(call(S::gnm_ding_dong, uint64_t(vqid), 5) == 0 && value32(label) == 0xfeed && value32(read_pointer) == 5);
        assert(call(S::gnm_ding_dong, 99, 5) == 0 && call(S::gnm_unmap_compute, uint64_t(vqid)) == 0);
        assert(call(S::gnm_ding_dong, uint64_t(vqid), 9) == 0 && value32(read_pointer) == 5); // Unmapped: ignored.
    }
    assert(call(S::gnm_tessellation_offchip) == 0x800000);
    assert(memory.write(0x11900, "named", 6) && call(S::thread_getname, 1, 0x11900) == 0 && value32(0x11900) == 0);
    assert(call(S::thread_getname, 1, 0) == kernel_error(fault));
    // The game's stdout/stderr text is kept for the session report.
    assert(memory.write(0x11900, "Fatal error!", 12) && call(S::write, 1, 0x11900, 12) == 12 && call(S::write, 2, 0x11900, 5) == 5);
    assert(kernel.console() == "Fatal error!Fatal");
    // Trophy queries: zero trophies past each structure's size field.
    {
        uint8_t details[0x40]; std::memset(details, 0xff, sizeof(details)); put_le(details, 0, 0x20, 8);
        assert(memory.write(0x11a00, details, sizeof(details)) && memory.write(0x11a80, details, sizeof(details)));
        assert(call(S::trophy_game_info, 1, 1, 0x11a00, 0x11a80) == 0);
        assert(value32(0x11a00) == 0x20 && value32(0x11a08) == 0 && value32(0x11a1c) == 0 && value32(0x11a20) == 0xffffffffU);
        assert(value32(0x11a88) == 0 && value32(0x11aa0) == 0xffffffffU);
        assert(memory.write(0x11a00, details, sizeof(details)) && call(S::trophy_unlock_state, 1, 1, 0x11a00, 0x11a10) == 0);
        assert(call(S::trophy_no_icon, 1, 1, 0, 0x11a10) == signed32(0x80551614U));
        assert(value32(0x11a00) == 0 && value32(0x11a0c) == 0 && value32(0x11a10) == 0);
    }
    // MutexReltimedlockNp locks, or times out while another owner holds it.
    assert(call(S::mutex_init, 0x11b00) == 0 && call(S::mutex_reltimedlock, 0x11b00, 1000) == 0);
    assert(call(S::mutex_reltimedlock, 0x11b00, 2000) == kernel_error(timedout) || call(S::mutex_reltimedlock, 0x11b00, 2000) == kernel_error(deadlk));
    assert(call(S::mutex_unlock, 0x11b00) == 0 && call(S::mutex_destroy, 0x11b00) == 0);
    assert(call(S::attr_getschedparam, 0x11b40, 0x11b48) == 0 && value32(0x11b48) == 700);
    // sceRtcGetTime_t: 2000-01-01 00:00:01 UTC.
    {
        uint8_t date[16]{}; put_le(date, 0, 2000, 2); put_le(date, 2, 1, 2); put_le(date, 4, 1, 2); put_le(date, 10, 1, 2);
        assert(memory.write(0x11a00, date, sizeof(date)) && call(S::rtc_time_t, 0x11a00, 0x11a40) == 0 && value32(0x11a40) == 946684801U);
    }
    // sceRtc tick arithmetic and date checks.
    {
        auto tick_at = [&](uint64_t address) { uint8_t w[8]{}; assert(memory.read(address, w, 8)); return get_le(w, 8); };
        auto set_tick = [&](uint64_t address, uint64_t value) { uint8_t w[8]; put_le(w, 0, value, 8); assert(memory.write(address, w, 8)); };
        auto date_tick = [&](unsigned y, unsigned m, unsigned d) {
            uint8_t date[16]{}; put_le(date, 0, y, 2); put_le(date, 2, m, 2); put_le(date, 4, d, 2); put_le(date, 6, 7, 2);
            assert(memory.write(0x11a00, date, sizeof(date)) && call(S::rtc_get_tick, 0x11a00, 0x11a20) == 0);
            return tick_at(0x11a20);
        };
        const uint64_t jan31 = date_tick(2024, 1, 31);
        assert(call(S::rtc_add_seconds, 0x11a30, 0x11a20, uint64_t(-5)) == 0 && tick_at(0x11a30) == jan31 - 5000000);
        assert(call(S::rtc_add_days, 0x11a30, 0x11a20, 0xffffffffULL) == 0 && tick_at(0x11a30) == jan31 - 86400000000ULL); // int32 -1
        assert(call(S::rtc_add_weeks, 0x11a30, 0x11a20, 2) == 0 && tick_at(0x11a30) == jan31 + 14 * 86400000000ULL);
        assert(call(S::rtc_add_micro, 0x11a30, 0x11a20, 7) == 0 && tick_at(0x11a30) == jan31 + 7);
        // A month after January 31st of a leap year is February 29th, at the same time; a year after that, February 28th.
        assert(call(S::rtc_add_months, 0x11a30, 0x11a20, 1) == 0 && tick_at(0x11a30) == date_tick(2024, 2, 29));
        set_tick(0x11a40, tick_at(0x11a20));
        assert(call(S::rtc_add_years, 0x11a30, 0x11a40, 1) == 0 && tick_at(0x11a30) == date_tick(2025, 2, 28));
        set_tick(0x11a40, jan31);
        assert(call(S::rtc_add_months, 0x11a30, 0x11a40, 0xfffffff3ULL) == 0 && tick_at(0x11a30) == date_tick(2022, 12, 31)); // -13
        assert(call(S::rtc_add_years, 0x11a30, 0x11a40, 0xffffeffaULL) == signed32(0x80b50008U)); // Before year 1.
        set_tick(0x11a50, jan31 + 1);
        assert(call(S::rtc_compare, 0x11a40, 0x11a50) == 1 && call(S::rtc_compare, 0x11a50, 0x11a40) == 0 && call(S::rtc_compare, 0x11a40, 0x11a40) == 1);
        assert(call(S::rtc_day_of_week, 2024, 1, 31) == 3 && call(S::rtc_day_of_week, 1, 1, 1) == 1 && call(S::rtc_day_of_week, 2023, 2, 29) == signed32(0x80b5000aU));
        assert(call(S::rtc_days_in_month, 2024, 2) == 29 && call(S::rtc_days_in_month, 1900, 2) == 28 && call(S::rtc_days_in_month, 2024, 13) == signed32(0x80b50009U));
        assert(call(S::rtc_leap_year, 2000) == 1 && call(S::rtc_leap_year, 2100) == 0 && call(S::rtc_leap_year, 0) == signed32(0x80b50008U));
        uint8_t date[16]{}; put_le(date, 0, 2023, 2); put_le(date, 2, 2, 2); put_le(date, 4, 28, 2); put_le(date, 6, 23, 2);
        assert(memory.write(0x11a00, date, sizeof(date)) && call(S::rtc_check_valid, 0x11a00) == 0);
        put_le(date, 4, 29, 2); assert(memory.write(0x11a00, date, sizeof(date)) && call(S::rtc_check_valid, 0x11a00) == signed32(0x80b5000aU));
        put_le(date, 4, 1, 2); put_le(date, 8, 60, 2); assert(memory.write(0x11a00, date, sizeof(date)) && call(S::rtc_check_valid, 0x11a00) == signed32(0x80b5000cU));
        // UTC to local and back; time_t and FILETIME round trips.
        assert(call(S::rtc_utc_to_local, 0x11a40, 0x11a50) == 0 && call(S::rtc_local_to_utc, 0x11a50, 0x11a30) == 0 && tick_at(0x11a30) == jan31);
        assert(call(S::rtc_set_time_t, 0x11a00, 946684801) == 0 && call(S::rtc_time_t, 0x11a00, 0x11a40) == 0 && value32(0x11a40) == 946684801U);
        assert(call(S::rtc_get_filetime, 0x11a00, 0x11a40) == 0 && tick_at(0x11a40) == 125911584010000000ULL); // 2000-01-01 00:00:01
        assert(call(S::rtc_set_filetime, 0x11a60, 125911584010000000ULL) == 0);
        uint8_t a[16], b[16]; assert(memory.read(0x11a00, a, 16) && memory.read(0x11a60, b, 16) && !std::memcmp(a, b, 16));
        assert(resolve_libkernel("HWxHOdbM-Pg", "libSceRtc", "libSceRtc", 1) == S::rtc_current_tick);
        assert(resolve_libkernel("CL6y9q-XbuQ", "libSceRtc", "libSceRtc", 1) == S::rtc_add_months);
        // RFC 3339 and RFC 2822 text; DOS time both ways. 2024-01-31 07:00:00.123456 UTC.
        set_tick(0x11a40, jan31 + 123456);
        char text[48]{};
        assert(call(S::rtc_format_3339, 0x11b00, 0x11a40, 0) == 0 && memory.read(0x11b00, text, 24) && !std::strcmp(text, "2024-01-31T07:00:00.12Z"));
        assert(call(S::rtc_format_3339, 0x11b00, 0x11a40, uint64_t(-330)) == 0 && memory.read(0x11b00, text, 29) && !std::strcmp(text, "2024-01-31T01:30:00.12-05:30"));
        assert(call(S::rtc_format_2822, 0x11b00, 0x11a40, 120) == 0 && memory.read(0x11b00, text, 32) && !std::strcmp(text, "Wed, 31 Jan 2024 09:00:00 +0200"));
        assert(call(S::rtc_format_2822, 0x11b00, 0x11a40, 0) == 0 && memory.read(0x11b00, text, 32) && !std::strcmp(text, "Wed, 31 Jan 2024 07:00:00 +0000"));
        assert(call(S::rtc_format_3339, 0, 0x11a40, 0) == signed32(0x80b50001U) && call(S::rtc_format_3339_local, 0x11b00, 0) == 0);
        uint8_t dos_date[16]{};
        put_le(dos_date, 0, 2024, 2); put_le(dos_date, 2, 1, 2); put_le(dos_date, 4, 31, 2); put_le(dos_date, 6, 7, 2); put_le(dos_date, 8, 30, 2); put_le(dos_date, 10, 59, 2);
        assert(memory.write(0x11b40, dos_date, 16) && call(S::rtc_get_dos, 0x11b40, 0x11b60) == 0);
        const uint32_t dos = uint32_t(value32(0x11b60));
        assert(dos == (29u | 30u << 5 | 7u << 11 | 31u << 16 | 1u << 21 | 44u << 25));
        assert(call(S::rtc_set_dos, 0x11b80, dos) == 0);
        uint8_t back_dos[16];
        assert(memory.read(0x11b80, back_dos, 16) && get_le(back_dos, 2) == 2024 && get_le(back_dos + 4, 2) == 31 && get_le(back_dos + 10, 2) == 58);
        put_le(dos_date, 2, 13, 2);
        assert(memory.write(0x11b40, dos_date, 16) && call(S::rtc_get_dos, 0x11b40, 0x11b60) == signed32(0x80b50009U));
        // Parsing RFC 3339 and RFC 2822 back to UTC ticks; malformed text is a parse error.
        auto parse = [&](S service, const char* string) {
            assert(memory.write(0x11b00, string, std::strlen(string) + 1));
            return call(service, 0x11a50, 0x11b00);
        };
        assert(parse(S::rtc_parse_3339, "2024-01-31T07:00:00.12Z") == 0 && tick_at(0x11a50) == jan31 + 120000);
        assert(parse(S::rtc_parse_3339, "2024-01-31T01:30:00.123456-05:30") == 0 && tick_at(0x11a50) == jan31 + 123456);
        assert(parse(S::rtc_parse_3339, "2024-01-31t07:00:00z") == 0 && tick_at(0x11a50) == jan31);
        assert(parse(S::rtc_parse_any, "Wed, 31 Jan 2024 09:00:00 +0200") == 0 && tick_at(0x11a50) == jan31);
        assert(parse(S::rtc_parse_any, "Wed, 1 Feb 2024 07:00:00 GMT") == 0 && tick_at(0x11a50) == jan31 + 86400000000ULL);
        assert(parse(S::rtc_parse_any, "2024-01-31T07:00:00Z") == 0 && tick_at(0x11a50) == jan31);
        for (const char* bad : {"", "garbage", "2024-13-01T00:00:00Z", "2023-02-29T00:00:00Z", "2024-01-31T07:00:00", "2024-01-31T07:00:00.Z",
                                "2024-01-31T07:00:00Z junk", "Wed, 31 Foo 2024 07:00:00 +0000", "Wed, 31 Jan 2024 07:00:00 +2400"})
            assert(parse(S::rtc_parse_any, bad) == signed32(0x80b50007U));
        assert(parse(S::rtc_parse_3339, "Wed, 31 Jan 2024 07:00:00 +0000") == signed32(0x80b50007U)); // RFC 3339 only
        assert(call(S::rtc_parse_3339, 0, 0x11b00) == signed32(0x80b50001U));
        // What the format calls write parses back.
        set_tick(0x11a40, jan31 + 340000);
        assert(call(S::rtc_format_3339, 0x11b00, 0x11a40, uint64_t(-90)) == 0 && call(S::rtc_parse_3339, 0x11a50, 0x11b00) == 0 && tick_at(0x11a50) == jan31 + 340000);
        assert(call(S::rtc_format_2822, 0x11b00, 0x11a40, 600) == 0 && call(S::rtc_parse_any, 0x11a50, 0x11b00) == 0 && tick_at(0x11a50) == jan31);
    }
    // Timed locks take a deadline (CLOCK_REALTIME timespec) or a relative time in microseconds.
    {
        assert(resolve_libkernel("Io9+nTKXZtA", "libScePosix", "libScePosix", 1) == S::mutex_timedlock_abs);
        // pthread_cond_timedwait: the FEX gate turns its absolute deadline into microseconds (pthread_token).
        assert(resolve_libkernel("27bAgiJmOh0", "libkernel", "libkernel", 1) == S::cond_timedwait);
        assert(resolve_libkernel("BmMjYxmew1w", "libkernel", "libkernel", 1) == S::cond_timedwait);
        assert(resolve_libkernel("dYv-+If2GPk", "libkernel", "libkernel", 1) == S::rwlock_rd_us);
        // A deadline in 1970 has passed: an unlocked mutex is taken at once, a held one is not waited for.
        uint8_t past[16]{}; put_le(past, 0, 1, 8);
        assert(memory.write(0x11f00, past, sizeof(past)));
        assert(call(S::mutex_init, 0x11f20) == 0);
        assert(call(S::mutex_timedlock_abs, 0x11f20, 0x11f00) == 0);
        const auto held = call(S::mutex_timedlock_abs, 0x11f20, 0x11f00);
        assert(held == kernel_error(timedout) || held == kernel_error(deadlk));
        assert(call(S::mutex_unlock, 0x11f20) == 0 && call(S::mutex_destroy, 0x11f20) == 0);
        // Attributes: a new one reports SCHED_OTHER and a 4 KiB guard.
        assert(call(S::attr_getpolicy, 0x11b40, 0x11f40) == 0 && value32(0x11f40) == 2);
        assert(call(S::attr_getinherit, 0x11b40, 0x11f40) == 0 && value32(0x11f40) == 4);
    }
    // libSceZlib: a zlib stream (Python's zlib.compress(level 9) of 150 lines,
    // 2400 bytes) inflated into a game buffer, its id given by WaitForDone.
    {
        static const char stream[] =
            "\x78\xda\x5d\xd5\xbb\x4d\x04\x41\x14\x45\x41\x9f\x28\x36\x84\xb9\xdd\xaf\x7f\x41\xac\x84\x44\x04\x8b\x87\x44\x00\x88\xe8\xc1\x9d"
            "\x32\x8f\x57\xde\x79\xbe\x7e\xde\x3f\xea\xf1\xfb\xfd\xf5\xf9\xb8\xae\xeb\xed\x79\xeb\xd0\x8d\xee\x74\xd1\x83\x9e\xf4\xa2\x37\x7d"
            "\xee\x1d\x7c\xc1\x17\x7c\xc1\x17\x7c\xc1\x17\x7c\xc1\x17\x7c\xc1\xd7\xf0\x35\x7c\x0d\x5f\xc3\xd7\xf0\x35\x7c\x0d\x5f\xc3\xd7\xf0"
            "\x35\x7c\x1d\x5f\xc7\xd7\xf1\x75\x7c\x1d\x5f\xc7\xd7\xf1\x75\x7c\x1d\x5f\xc7\x57\xf8\x0a\x5f\xe1\x2b\x7c\x85\xaf\xf0\x15\xbe\xc2"
            "\x57\xf8\x0a\xdf\xc0\x37\xf0\x0d\x7c\x03\xdf\xc0\x37\xf0\x0d\x7c\x03\xdf\xc0\x37\xf0\x4d\x7c\x13\xdf\xc4\x37\xf1\x4d\x7c\x13\xdf"
            "\xc4\x37\xf1\x4d\x7c\x13\xdf\xc2\xb7\xf0\x2d\x7c\x0b\xdf\xc2\xb7\xf0\x2d\x7c\x0b\xdf\xc2\xb7\xf0\x6d\x7c\x1b\xdf\xc6\xb7\xf1\x6d"
            "\x7c\x1b\xdf\xc6\xb7\xf1\x6d\x7c\x1b\xdf\xc1\x77\xf0\x1d\x7c\x07\xdf\xc1\x77\xf0\x1d\x7c\x07\xdf\xc1\x77\xee\xbe\xf0\x8f\xf0\x8f"
            "\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f"
            "\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f"
            "\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xf0\x8f\xfc\xff"
            "\xe3\x0f\xc1\x28\xac\xca";
        constexpr uint32_t stream_size = sizeof(stream) - 1;
        static_assert(stream_size == 326, "the stream above");
        std::string expected;
        for (int line = 0; line < 150; ++line) {
            char text[32];
            std::snprintf(text, sizeof(text), "MaxPS4 zlib %03d\n", line);
            expected += text;
        }
        assert(expected.size() == 2400);
        constexpr uint64_t source = 0x10400, out = 0x11000, id = 0x10f00, waited = 0x10f08, length = 0x10f10, status = 0x10f14, timeout = 0x10f18;
        auto inflate = [&](uint64_t from, uint32_t size, uint32_t room) { return kernel.invoke(S::zlib_inflate, {from, size, out, room, id}); };
        auto word64 = [&](uint64_t address) { uint8_t w[8]{}; assert(memory.read(address, w, 8)); return get_le(w, 8); };
        assert(memory.write(source, stream, stream_size));
        assert(inflate(source, stream_size, 0x1000) == signed32(0x81120032U)); // not initialized
        assert(call(S::zlib_init, 0, 0) == 0 && call(S::zlib_init, 0, 0) == signed32(0x81120033U));
        // Whole: 2400 bytes in a 4 KiB buffer.
        assert(inflate(source, stream_size, 0x1000) == 0 && word64(id) == 1);
        uint8_t ten_ms[4]; put_le(ten_ms, 0, 10, 4);
        assert(memory.write(timeout, ten_ms, 4));
        assert(call(S::zlib_wait, waited, timeout) == 0 && word64(waited) == 1);
        assert(call(S::zlib_result, 1, length, status) == 0 && value32(length) == 2400 && value32(status) == 0);
        std::string got(2400, '\0');
        assert(memory.read(out, got.data(), got.size()) && got == expected);
        assert(call(S::zlib_wait, waited, timeout) == signed32(0x81120027U)); // nothing more: timed out
        // Too small: 2 KiB filled, then no space.
        assert(inflate(source, stream_size, 0x800) == 0 && word64(id) == 2);
        assert(call(S::zlib_wait, waited, 0) == 0 && word64(waited) == 2);
        assert(call(S::zlib_result, 2, length, status) == 0 && value32(length) == 0x800 && value32(status) == 0x8112001CU);
        // A game may pass more than its stream: the unmapped rest is not read.
        assert(inflate(source, 0x40000, 0x1000) == 0 && call(S::zlib_wait, waited, 0) == 0);
        assert(call(S::zlib_result, word64(waited), length, status) == 0 && value32(length) == 2400 && value32(status) == 0);
        // A damaged stream fails (the Adler-32 checksum at least); a bad size is refused.
        char damaged[sizeof(stream)];
        std::memcpy(damaged, stream, sizeof(stream));
        damaged[100] = char(damaged[100] ^ 0x10);
        assert(memory.write(source, damaged, stream_size));
        assert(inflate(source, stream_size, 0x1000) == 0 && call(S::zlib_wait, waited, 0) == 0);
        assert(call(S::zlib_result, word64(waited), length, status) == 0 && value32(status) == 0x811200FFU);
        assert(inflate(source, stream_size, 0x1001) == signed32(0x81120016U) && inflate(source, stream_size, 0x10800) == signed32(0x81120016U));
        assert(call(S::zlib_result, 99, length, status) == signed32(0x81120002U)); // not found
        assert(call(S::zlib_finalize) == 0 && call(S::zlib_finalize) == signed32(0x81120032U));
        assert(resolve_libkernel("TLar1HULv1Q", "libSceZlib", "libSceZlib", 1) == S::zlib_inflate);
        assert(general_only(S::zlib_wait));
    }
    // libScePngDec: a 3x2 RGB image (its second row filtered Up) and a 2x2
    // two-bit palette image, Adam7-interlaced, entry 0 transparent (pixels as
    // libpng gives them).
    {
        static const char rgb[] =
            "\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0d\x49\x48\x44\x52\x00\x00\x00\x03\x00\x00\x00\x02\x08\x02\x00\x00\x00\x12\x16\xf1"
            "\x4d\x00\x00\x00\x15\x49\x44\x41\x54\x78\xda\x63\xe0\x12\x91\xd3\x30\xb2\x71\x0b\x88\x62\x8a\x82\x01\x00\x28\x00\x04\xef\x06\x5b"
            "\xfb\xbf\x00\x00\x00\x00\x49\x45\x4e\x44\xae\x42\x60\x82";
        static const char palette[] =
            "\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0d\x49\x48\x44\x52\x00\x00\x00\x02\x00\x00\x00\x02\x02\x03\x00\x00\x01\x78\xdf\xd5"
            "\x21\x00\x00\x00\x09\x50\x4c\x54\x45\xff\x00\x00\x00\xff\x00\x00\x00\xff\x2d\x4a\xcd\x8a\x00\x00\x00\x01\x74\x52\x4e\x53\x00\x40"
            "\xe6\xd8\x66\x00\x00\x00\x0e\x49\x44\x41\x54\x78\xda\x63\x60\x60\x70\x60\x98\x00\x00\x01\x56\x00\xd1\xc6\x68\x7a\x52\x00\x00\x00"
            "\x00\x49\x45\x4e\x44\xae\x42\x60\x82";
        static_assert(sizeof(rgb) - 1 == 78 && sizeof(palette) - 1 == 105, "the files above");
        constexpr uint64_t file = 0x10400, image = 0x11000, create = 0x10f00, handle = 0x10f10, param = 0x10f20, info = 0x10f40;
        auto word = [&](uint64_t address) { uint8_t w[4]{}; assert(memory.read(address, w, 4)); return uint32_t(get_le(w, 4)); };
        auto half = [&](uint64_t address) { uint8_t w[2]{}; assert(memory.read(address, w, 2)); return unsigned(get_le(w, 2)); };
        uint8_t create_param[12]{};
        put_le(create_param, 0, 12, 4); put_le(create_param, 8, 4096, 4);
        assert(memory.write(create, create_param, sizeof(create_param)));
        assert(call(S::png_query, create) == 16 && call(S::png_query, 0) == signed32(0x80690003U));
        assert(call(S::png_create, create, 0x10e00, 16, handle) == 0 && word(handle) == 0x10e00);
        auto decode = [&](const char* data, uint32_t size, uint32_t format, uint32_t alpha, uint32_t pitch, uint32_t room) {
            assert(memory.write(file, data, size));
            uint8_t wire[32]{};
            put_le(wire, 0, file, 8); put_le(wire, 8, image, 8); put_le(wire, 16, size, 4); put_le(wire, 20, room, 4);
            put_le(wire, 24, format, 2); put_le(wire, 26, alpha, 2); put_le(wire, 28, pitch, 4);
            assert(memory.write(param, wire, sizeof(wire)));
            return call(S::png_decode, 0x10e00, param, info);
        };
        // RGB with the caller's alpha, rows 16 bytes apart: the padding is left alone.
        std::vector<uint8_t> fill(64, 0xee);
        assert(memory.write(image, fill.data(), fill.size()));
        assert(decode(rgb, 78, 0, 0x80, 16, 64) == (3 << 16 | 2));
        const uint8_t want_rgb[2][16] = {{10, 20, 30, 0x80, 40, 50, 60, 0x80, 70, 80, 90, 0x80, 0xee, 0xee, 0xee, 0xee},
                                         {100, 110, 120, 0x80, 130, 140, 150, 0x80, 160, 170, 180, 0x80, 0xee, 0xee, 0xee, 0xee}};
        uint8_t got[32];
        assert(memory.read(image, got, 32) && !std::memcmp(got, want_rgb, 32));
        assert(word(info) == 3 && word(info + 4) == 2 && half(info + 8) == 3 && half(info + 10) == 8 && word(info + 12) == 0);
        // BGRA swaps red and blue; a buffer too small is refused.
        assert(decode(rgb, 78, 1, 0xff, 0, 24) == (3 << 16 | 2));
        assert(memory.read(image, got, 4) && got[0] == 30 && got[1] == 20 && got[2] == 10 && got[3] == 0xff);
        assert(decode(rgb, 78, 0, 0xff, 0, 23) == signed32(0x80690002U));
        // Palette, interlaced, tRNS: CLUT, 2 bits, flags Adam7 | tRNS.
        assert(decode(palette, 105, 0, 0xff, 0, 16) == (2 << 16 | 2));
        const uint8_t want_palette[16] = {255, 0, 0, 0, 0, 255, 0, 255, 0, 0, 255, 255, 0, 255, 0, 255};
        assert(memory.read(image, got, 16) && !std::memcmp(got, want_palette, 16));
        assert(half(info + 8) == 4 && half(info + 10) == 2 && word(info + 12) == 3);
        // ParseHeader alone; a damaged signature is invalid data.
        uint8_t parse[16]{};
        put_le(parse, 0, file, 8); put_le(parse, 8, 105, 4);
        assert(memory.write(param, parse, sizeof(parse)) && memory.write(info, fill.data(), 16));
        assert(call(S::png_parse_header, param, info) == 0 && word(info) == 2 && word(info + 12) == 3);
        assert(memory.write(file, "\x89PNX", 4) && call(S::png_parse_header, param, info) == signed32(0x80690010U));
        assert(call(S::png_delete, 0x10e00) == 0 && call(S::png_decode, 0, param, info) == signed32(0x80690004U));
        assert(resolve_libkernel("WC216DD3El4", "libScePngDec", "libScePngDec", 1) == S::png_decode);
    }
    // sceAudioOutGetLastOutputTime: 0 before any output, then the process time of
    // the last buffer's start (here the output just made).
    {
        assert(call(S::audio_init) == 0);
        const auto port = kernel.invoke(S::audio_open, {1, 0, 0, 256, 48000, 1});
        assert(port > 0);
        uint8_t when[8]; put_le(when, 0, ~0ull, 8);
        assert(memory.write(0x10f00, when, 8) && call(S::audio_last_time, uint64_t(port), 0x10f00) == 0);
        assert(memory.read(0x10f00, when, 8) && get_le(when, 8) == 0);
        const auto before = call(S::process_time);
        assert(call(S::audio_output, uint64_t(port), 0) == 0);
        assert(call(S::audio_last_time, uint64_t(port), 0x10f00) == 0 && memory.read(0x10f00, when, 8));
        assert(int64_t(get_le(when, 8)) >= before && int64_t(get_le(when, 8)) <= call(S::process_time));
        assert(call(S::audio_last_time, 99, 0x10f00) == signed32(0x80260003U) && call(S::audio_last_time, uint64_t(port), 0) == signed32(0x80260004U));
        assert(memory.write(0x10f00, "0123456789abcdef0123456789abcdef", 32) && call(S::audio_system_state, 0x10f00) == 0);
        assert(memory.read(0x10f00, when, 8) && get_le(when, 8) == 0);
        // A buffer output: the samples sent (frames x channels); Outputs: the frames per buffer.
        assert(call(S::audio_output, uint64_t(port), 0x11000) == 512);
        uint8_t entries[16] = {};
        put_le(entries, 0, uint64_t(port), 4); put_le(entries, 8, 0x11000, 8);
        assert(memory.write(0x10f40, entries, sizeof(entries)) && call(S::audio_outputs, 0x10f40, 1) == 256);
        assert(call(S::audio_close, uint64_t(port)) == 0);
        assert(resolve_libkernel("Ptlts326pds", "libSceAudioOut", "libSceAudioOut", 1) == S::audio_last_time);
    }
    // Save dialog status follows UpdateStatus; user colors; the foreground user.
    {
        assert(call(S::save_dialog_init) == 0 && resolve_libkernel("ERKzksauAJA", "libSceSaveDataDialog", "libSceSaveDataDialog", 1) == S::save_dialog_update);
        assert(call(S::save_dialog_update) == 1 && call(S::save_dialog_open, 0) == 0 && call(S::save_dialog_update) == 3 && call(S::save_dialog_term) == 0);
        assert(call(S::answer_true) == 1 && resolve_libkernel("en7gNVnh878", "libSceSaveDataDialog", "libSceSaveDataDialog", 1) == S::answer_true);
        assert(call(S::user_color, 1, 0x10f00) == 0 && value32(0x10f00) == 0 && call(S::user_color, 2, 0x10f00) == 0 && value32(0x10f00) == 1);
        assert(call(S::user_color, 4, 0x10f00) == 0 && value32(0x10f00) == 3 && call(S::user_color, 1, 0) == signed32(0x80960005U));
        assert(resolve_libkernel("eNb53LQJmIM", "libSceUserService", "libSceUserService", 1) == S::user_initial);
    }
    // pthread_mutex_isowned_np: 1 for the holder only; reltimedwait_np on its own service.
    {
        assert(call(S::mutex_init, 0x10f20) == 0 && call(S::mutex_isowned, 0x10f20) == 0);
        assert(call(S::mutex_lock, 0x10f20) == 0 && call(S::mutex_isowned, 0x10f20) == 1);
        assert(call(S::mutex_unlock, 0x10f20) == 0 && call(S::mutex_isowned, 0x10f20) == 0 && call(S::mutex_destroy, 0x10f20) == 0);
        assert(call(S::mutex_isowned, 0x10f60) == 0); // no mutex there
        assert(resolve_libkernel("K953PF5u6Pc", "libScePosix", "libScePosix", 1) == S::cond_reltimedwait && general_only(S::cond_reltimedwait));
        assert(resolve_libkernel("W6OrTBO95UY", "libkernel", "libkernel", 1) == S::mutex_isowned);
    }
    // What Call of Duty: Modern Warfare Remastered called unbound: pool statistics
    // (zeros), party members (not in a party).
    {
        assert(memory.write(0x10f00, "0123456789abcdef0123456789abcdef", 32) && call(S::pool_stats, 1, 0x10f00) == 0);
        assert(value32(0x10f00) == 0 && value32(0x10f1c) == 0 && call(S::pool_stats, 1, 0) == 0);
        assert(call(S::np_party_members, 0x10f00) == signed32(0x80552506U));
        assert(call(S::np_party_state, 0x10f00) == 0 && (value32(0x10f00) & 0xffff) == 2);
        for (auto [nid, library] : {std::pair{"16sMmVuOvgU", "libSceHttp"}, {"-PoIzr3PEk0", "libSceSsl"}, {"3OnubUs02UM", "libSceNpWebApi"}})
            assert(resolve_libkernel(nid, library, library, 1) == S::pool_stats);
        assert(resolve_libkernel("T2UOKf00ZN0", "libSceNpParty", "libSceNpParty", 1) == S::np_party_members);
        // Then its WebApi context and callbacks with nothing to report.
        assert(resolve_libkernel("G3AnLNdRBjE", "libSceNpWebApi", "libSceNpWebApi", 1) == S::net_pool && call(S::net_pool, 1, 0x10000) > 0);
        // Web API 1: handles and filters open, a context and its requests do not (signed out).
        for (const char* nid : {"79M-JqvvGo0", "y5Ta5JCzQHY", "sIFx734+xys"})
            assert(resolve_libkernel(nid, "libSceNpWebApi", "libSceNpWebApi", 1) == S::net_pool);
        for (const char* nid : {"x1Y7yiYSk7c", "rdgs5Z1MyFw", "kVbL4hL3K7w", "CQtPRSF6Ds8", "k210oKgP80Y"})
            assert(resolve_libkernel(nid, "libSceNpWebApi", "libSceNpWebApi", 1) == S::np_signed_out);
        assert(resolve_libkernel("asz3TtIqGF8", "libSceNpWebApi", "libSceNpWebApi", 1) == S::succeed);
        assert(resolve_libkernel("Ec63y59l9tw", "libSceNpManager", "libSceNpManager", 1) == S::succeed);
        // No system certificates: 24 bytes cleared, not one more.
        assert(resolve_libkernel("TDfQqO-gMbY", "libSceSsl", "libSceSsl", 1) == S::ssl_ca_certs);
        assert(memory.write(0x10f00, "0123456789abcdef0123456789abcdef", 32) && call(S::ssl_ca_certs, 1, 0x10f00) == 0);
        assert(value32(0x10f00) == 0 && value32(0x10f14) == 0 && value32(0x10f18) == 0x62613938);
        assert(call(S::ssl_ca_certs, 1, 0) == kernel_error(ps4::inval));
        assert(resolve_libkernel("htyBOoWeS58", "libSceHttp", "libSceHttp", 1) == S::succeed);
        for (const char* nid : {"VfRSmPmj8Q8", "GImICnh+boA", "uFJpaKNBAj4", "KswxLxk4c1Y", "aJZyCcHxzu4", "mjjTXh+NHWY",
                                "xViqJdDgKl0", "cRILAEvn+9M", "-QglDeRr8D8", "OzKvTvg3ZYU"})
            assert(resolve_libkernel(nid, "libSceNpManager", "libSceNpManager", 1) == S::succeed);
        assert(resolve_libkernel("C0gNCiRIi4U", "libSceNpManager", "libSceNpManager", 1) == S::np_signed_out);
        for (const char* nid : {"39iV5E1HoCk", "ynFKQ5bfGks"}) assert(resolve_libkernel(nid, "libSceSysmodule", "libSceSysmodule", 1) == S::succeed);
        assert(resolve_libkernel("+g+UP8Pyfmo", "libkernel", "libkernel", 1) == S::succeed);
        assert(resolve_libkernel("1Odcw19nADw", "libScePad", "libScePad", 1) == S::pad_info);
        for (const char* nid : {"u-WrYDaJA3k", "gThZqM5PYlQ", "JXRC5n0RQls", "GZB2v0XnG0k", "-tbc2SxQD60", "l4Q2dWEH6UM", "U-+7HsswcIs",
                                "uBIN24Tv2MI", "nPzb7Ly-VjE"})
            assert(resolve_libkernel(nid, "libSceNgs2", "libSceNgs2", 1) == S::succeed);
        // sceNgs2SystemGetUserData: none kept.
        assert(resolve_libkernel("4lFaRxd-aLs", "libSceNgs2", "libSceNgs2", 1) == S::ngs2_user_data);
        assert(memory.write(0x10f00, "0123456789abcdef", 16) && call(S::ngs2_user_data, 0x1234, 0x10f00) == 0 && value32(0x10f00) == 0 && value32(0x10f04) == 0);
        assert(call(S::ngs2_user_data, 0, 0x10f00) == signed32(0x804A0230U));
        // Dialog progress bars, exception handlers, sync, mutex spin counts, the light bar, the clock.
        for (auto [nid, library] : {std::pair{"Gc5k1qcK4fs", "libSceMsgDialog"}, {"6H-71OdrpXM", "libSceMsgDialog"}, {"wTpfglkmv34", "libSceMsgDialog"},
                                    {"fH46Lag88XY", "libSceSaveDataDialog"}, {"V-uEeFKARJU", "libSceSaveDataDialog"}, {"hay1CfTmLyA", "libSceSaveDataDialog"},
                                    {"WkwEd3N7w0Y", "libkernel"}, {"Qhv5ARAoOEc", "libkernel"}, {"Y2OqwJQ3lr8", "libScePosix"}, {"5-ncLMtL5+g", "libScePosix"},
                                    {"frFuGprJmPc", "libkernel"}, {"iHuOWdvQVpg", "libScePad"}, {"d4fHLCGmY80", "libSceRtc"}, {"qhDBtIo+auw", "libSceRtc"},
                                    {"sV2tK+yOhBU", "libSceRtc"}, {"VLDUPKmw5L8", "libSceRtc"}, {"fFLgmNUpChg", "libSceRtc"}})
            assert(resolve_libkernel(nid, library, library, 1) == S::succeed);
        assert(resolve_libkernel("x4vQj3JKKmc", "libScePosix", "libScePosix", 1) == S::optional_zero);
        assert(resolve_libkernel("OxEIUqkByy4", "libkernel", "libkernel", 1) == S::optional_zero);
    }
    // Save data memory sync and backup, PlayGo's to-do list, Remote Play
    // (never starts), another title's save (not found), entitlement keys (none), the mutex kind.
    {
        for (auto [nid, library] : {std::pair{"wiT9jeC7xPw", "libSceSaveData"}, {"z1JA8-iJt3k", "libSceSaveData"}, {"gUPGiOQ1tmQ", "libScePlayGo"},
                 {"k1SwgkMSOM8", "libSceRemoteplay"}, {"BOwybKVa3Do", "libSceRemoteplay"}, {"xQeIryTX7dY", "libSceRemoteplay"}, {"mrNh78tBpmg", "libSceRemoteplay"}})
            assert(resolve_libkernel(nid, library, library, 1) == S::succeed);
        assert(resolve_libkernel("WAzWTZm1H+I", "libSceSaveData", "libSceSaveData", 1) == S::save_transfer_mount);
        assert(call(S::save_transfer_mount, 0x10f00, 0x10f40) == signed32(0x809F0008U) && call(S::save_transfer_mount, 0, 0x10f40) == signed32(0x809F0000U));
        assert(resolve_libkernel("XTWR0UXvcgs", "libSceAppContent", "libSceAppContent", 1) == S::entitlement_key);
        assert(call(S::entitlement_key, 1, 0x10f00, 0x10f40) == signed32(0x80D90007U) && call(S::entitlement_key, 1, 0, 0x10f40) == signed32(0x80D90002U));
        assert(resolve_libkernel("J9rlRuQ8H5s", "libScePosix", "libScePosix", 1) == S::mutexattr_settype);
    }
    // libSceNet offline: datagrams refused, random words, process time, sleep.
    {
        for (const char* nid : {"304ooNZxWDY", "gvD1greCu0A", "ghqRRVQxqKo", "Nd91WaWmG2w", "nCL0NyZsd5A"})
            assert(resolve_libkernel(nid, "libSceNet", "libSceNet", 1) == S::net_unavailable);
        assert(resolve_libkernel("G3O2j9f5z00", "libSceNet", "libSceNet", 1) == S::net_random);
        bool differs = false;
        uint32_t first = 0;
        for (int k = 0; k < 8; ++k) {
            assert(call(S::net_random, 0x10f00) == 0);
            const uint32_t word = uint32_t(value32(0x10f00));
            if (!k) first = word; else differs = differs || word != first;
        }
        assert(differs && call(S::net_random, 0) == signed32(0x80410116U));
        assert(memory.write(0x10f00, "0123456789abcdef", 16) && call(S::net_system_time, 0x10f00) == 0 && value32(0x10f04) < 0x100);
        assert(call(S::net_usleep, uint64_t(uint32_t(-5))) == signed32(0x80410116U) && call(S::net_usleep, 100) == 0);
    }
    // No camera, Move controller or VR headset.
    {
        assert(resolve_libkernel("p6n3Npi3YY4", "libSceCamera", "libSceCamera", 1) == S::succeed);
        assert(resolve_libkernel("BHn83xrF92E", "libSceCamera", "libSceCamera", 1) == S::camera_not_connected);
        assert(call(S::camera_not_connected) == signed32(0x802E0010U));
        assert(resolve_libkernel("HzC60MfjJxU", "libSceMove", "libSceMove", 1) == S::move_open && call(S::move_open) > 0);
        assert(resolve_libkernel("ttU+JOhShl4", "libSceMove", "libSceMove", 1) == S::answer_true);
        assert(resolve_libkernel("d2g5Ij7EUzo", "libSceHmd", "libSceHmd", 1) == S::hmd_disconnected && call(S::hmd_disconnected) == signed32(0x81110004U));
        assert(resolve_libkernel("thDt9upZlp8", "libSceHmd", "libSceHmd", 1) == S::hmd_device_info);
        assert(memory.write(0x10f00, "0123456789abcdef0123456789abcdef", 32) && call(S::hmd_device_info, 0x10f00) == 0);
        assert(value32(0x10f00) == 2 && value32(0x10f04) == 0 && value32(0x10f1c) == 0 && call(S::hmd_device_info, 0) == signed32(0x81110008U));
    }
    // libSceNpCommon: libkernel's mutexes and conditions, NpId comparisons.
    {
        assert(resolve_libkernel("uEwag-0YZPc", "libSceNpCommon", "libSceNpCommon", 1) == S::np_mutex_init);
        assert(resolve_libkernel("18j+qk6dRwk", "libSceNpCommon", "libSceNpCommon", 1) == S::mutex_lock);
        assert(resolve_libkernel("fhJ5uKzcn0w", "libSceNpCommon", "libSceNpCommon", 1) == S::np_thread_create);
        assert(resolve_libkernel("EjMsfO3GCIA", "libSceNpCommon", "libSceNpCommon", 1) == S::thread_join);
        assert(general_only(S::np_thread_create) && general_only(S::np_cond_timedwait));
        size_t count = 0, compat = 0;
        const auto* exports = libkernel_exports(count);
        for (size_t k = 0; k < count; ++k)
            if (!std::strcmp(exports[k].library, "libSceNpCommonCompat")) {
                ++compat;
                assert(exports[k].module && !std::strcmp(exports[k].module, "libSceNpCommon"));
            }
        assert(compat == 22);
        const uint64_t mutex = 0x10f00, recursive = 0x10f08, cond = 0x10f10;
        assert(call(S::np_mutex_init, mutex, path("np", 0x10f80), 0) == 0);
        assert(call(S::np_mutex_init, recursive, 0, 1) == 0);
        assert(call(S::mutex_lock, recursive) == 0 && call(S::mutex_lock, recursive) == 0); // recursive
        assert(call(S::mutex_unlock, recursive) == 0 && call(S::mutex_unlock, recursive) == 0);
        assert(call(S::mutex_lock, mutex) == 0 && call(S::mutex_lock, mutex) == kernel_error(deadlk)); // error check
        assert(call(S::np_cond_init, cond, 0, 0) == 0);
        const auto started = std::chrono::steady_clock::now();
        assert(call(S::np_cond_timedwait, cond, mutex, 20000) == signed32(0x8055800BU));
        assert(std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(15));
        assert(call(S::mutex_unlock, mutex) == 0 && call(S::cond_destroy, cond) == 0 && call(S::mutex_destroy, mutex) == 0);
        // SceNpId: text[16], terminator, padding[3], opt[8], reserved[8].
        uint8_t a[36]{}, b[36]{};
        std::memcpy(a, "player_one", 10); std::memcpy(b, "player_one", 10);
        b[14] = 'x'; // after the terminator: not compared
        assert(memory.write(0x11000, a, 36) && memory.write(0x11040, b, 36));
        assert(call(S::np_cmp_npid, 0x11000, 0x11040) == 0 && call(S::np_cmp_online_id, 0x11000, 0x11040) == 0);
        assert(call(S::np_cmp_npid_order, 0x11000, 0x11040, 0x11080) == 0 && value32(0x11080) == 0);
        b[30] = 1; // reserved
        assert(memory.write(0x11040, b, 36) && call(S::np_cmp_npid, 0x11000, 0x11040) == signed32(0x80550609U));
        assert(call(S::np_cmp_online_id, 0x11000, 0x11040) == 0);
        assert(call(S::np_cmp_npid_order, 0x11000, 0x11040, 0x11080) == 0 && value32(0x11080) == 0xffffffffu);
        assert(call(S::np_cmp_npid_order, 0x11040, 0x11000, 0x11080) == 0 && value32(0x11080) == 1);
        b[3] = 'Z'; // "plaZer_one" < "player_one"
        assert(memory.write(0x11040, b, 36) && call(S::np_cmp_online_id, 0x11000, 0x11040) == signed32(0x80550609U));
        assert(call(S::np_cmp_npid_order, 0x11000, 0x11040, 0x11080) == 0 && value32(0x11080) == 1);
        assert(call(S::np_cmp_npid, 0, 0x11040) == signed32(0x80550003U) && call(S::np_cmp_npid_order, 0x11000, 0x11040, 0) == signed32(0x80550003U));
        // Platform from opt[4..7]; online IDs.
        assert(call(S::np_platform_type, 0x11000) == 0);
        std::memcpy(a + 24, "ps4", 4);
        assert(memory.write(0x11000, a, 36) && call(S::np_platform_type, 0x11000) == 3);
        std::memcpy(a + 24, "psp2", 4);
        assert(memory.write(0x11000, a, 36) && call(S::np_platform_type, 0x11000) == 2);
        std::memcpy(a + 24, "pc\0\0", 4);
        assert(memory.write(0x11000, a, 36) && call(S::np_platform_type, 0x11000) == signed32(0x80550004U));
        assert(call(S::np_valid_online_id, 0x11000) == 1);
        a[0] = '_';
        assert(memory.write(0x11000, a, 36) && call(S::np_valid_online_id, 0x11000) == 0);
        a[0] = 'p'; a[16] = 1; // unterminated
        assert(memory.write(0x11000, a, 36) && call(S::np_valid_online_id, 0x11000) == 0);
        assert(memory.write(0x11000, "ab\0", 3) && call(S::np_valid_online_id, 0x11000) == 0);
        assert(call(S::np_sdk_version, 0x11000) == 0 && memory.read(0x11000, a, 5) && !std::memcmp(a, "9.00", 5));
        assert(call(S::np_clock_usec, 0x11000) == 0 && call(S::np_clock_usec, 0) == kernel_error(fault));
        // What NpToolkit registers with the system; sceImeParamInit.
        assert(resolve_libkernel("wuI7c7UNk0A", "libSceUserService", "libSceUserService", 1) == S::succeed);
        assert(resolve_libkernel("WmYDzdC4EHI", "libSceIme", "libSceIme", 1) == S::ime_param_init);
        std::vector<uint8_t> param(100, 0x5a);
        assert(memory.write(0x11000, param.data(), param.size()) && call(S::ime_param_init, 0x11000) == 0);
        assert(memory.read(0x11000, param.data(), param.size()) && get_le(param.data(), 4) == 0xffffffffu);
        assert(param[4] == 0 && param[95] == 0 && param[96] == 0x5a && call(S::ime_param_init, 0) == 0);
    }
    // Audio3d speaker arrays and a debug-only GNM query.
    {
        assert(resolve_libkernel("kEqqyDkmgdI", "libSceAudio3d", "libSceAudio3d", 1) == S::audio3d_speaker_size);
        assert(call(S::audio3d_speaker_size, 8, 1) == 32 + 8 * 64 && call(S::audio3d_speaker_size, 2, 0) == 32 + 2 * 32);
        uint8_t parameters[32]{};
        put_le(parameters, 0, 0x11400, 8); put_le(parameters, 8, 4, 4);
        assert(memory.write(0x11300, parameters, sizeof parameters));
        assert(call(S::audio3d_speaker_create, 0x11380, 0x11300) == 0);
        const uint64_t array = uint64_t(value32(0x11380)) | uint64_t(value32(0x11384)) << 32;
        assert(array && call(S::audio3d_speaker_mix, array, 0x11390, 4) == 0);
        float gains[4]{};
        assert(memory.read(0x11390, gains, sizeof gains) && gains[0] == 0.5f && gains[3] == 0.5f);
        assert(call(S::audio3d_speaker_mix, array, 0x11390, 3) == signed32(0x80EA0004U)); // count must match
        assert(call(S::audio3d_speaker_delete, array) == 0 && call(S::audio3d_speaker_delete, array) == signed32(0x80EA0004U));
        assert(call(S::audio3d_speaker_mix, array, 0x11390, 4) == signed32(0x80EA0004U));
        put_le(parameters, 8, 17, 4);
        assert(memory.write(0x11300, parameters, sizeof parameters) && call(S::audio3d_speaker_create, 0x11380, 0x11300) == signed32(0x80EA0004U));
        assert(call(S::gnm_debug_failure) == signed32(0x8EEE00FFU));
    }
    // libSceHttp's URI and response helpers (maxps4_ps4_http_uri.h).
    {
        assert(resolve_libkernel("IWalAn-guFs", "libSceHttp", "libSceHttp", 1) == S::http_uri_parse);
        assert(resolve_libkernel("Qq8SfuJJJqE", "libSceHttp", "libSceHttp", 1) == S::http_parse_status);
        assert(resolve_libkernel("hPTXo3bICzI", "libSceHttp", "libSceHttp", 1) == S::http_parse_header);
        auto invoke = [&](S service, PS4KernelCall c) { return kernel.invoke(service, c); };
        auto text = [&](uint64_t at) { char t[512]{}; assert(memory.read_cstring(at, t, sizeof t)); return std::string(t); };
        auto u64 = [&](uint64_t at) { uint8_t b[8]{}; assert(memory.read(at, b, 8)); return get_le(b, 8); };
        uint8_t element[80]{};
        auto field = [&](size_t k) { return text(get_le(element + 8 + 8 * k, 8)); };
        // Its size first, then into a pool: the path swept, the query and fragment with their marks.
        const uint64_t uri = path("https://user:pw@Example.com:8443/a/./b/../c?x=1#top", 0x11400);
        assert(invoke(S::http_uri_parse, {0, uri, 0, 0x11500, 0}) == 0 && u64(0x11500) == 6 + 5 + 3 + 12 + 5 + 5 + 5);
        assert(invoke(S::http_uri_parse, {0, uri, 0, 0, 0}) == http::invalid_value);
        assert(invoke(S::http_uri_parse, {0x11600, uri, 0x11700, 0, 40}) == http::out_of_memory);
        assert(invoke(S::http_uri_parse, {0x11600, uri, 0x11700, 0, 41}) == 0 && memory.read(0x11600, element, 80));
        assert(element[0] == 0 && get_le(element + 64, 2) == 8443 && get_le(element + 8, 8) == 0x11700);
        assert(field(0) == "https" && field(1) == "user" && field(2) == "pw" && field(3) == "Example.com");
        assert(field(4) == "/a/c" && field(5) == "?x=1" && field(6) == "#top");
        // Built back, whole or in part; the scheme's own port is left out.
        assert(invoke(S::http_uri_build, {0x11800, 0x11500, 256, 0x11600, http::with_all}) == 0);
        assert(text(0x11800) == "https://user:pw@Example.com:8443/a/c?x=1#top" && u64(0x11500) == 45);
        assert(invoke(S::http_uri_build, {0x11800, 0, 44, 0x11600, http::with_all}) == http::out_of_memory);
        uint8_t port[2] = {0xbb, 0x01}; // 443
        assert(memory.write(0x11600 + 64, port, 2));
        assert(invoke(S::http_uri_build, {0x11800, 0, 256, 0x11600, http::with_scheme | http::with_hostname | http::with_port | http::with_path}) == 0);
        assert(text(0x11800) == "https://Example.com/a/c");
        // A copy into another pool.
        assert(invoke(S::http_uri_copy, {0x11a00, 0x11600, 0x11b00, 0x11500, 256}) == 0 && u64(0x11500) == 41);
        assert(memory.read(0x11a00, element, 80) && get_le(element + 8, 8) == 0x11b00 && field(3) == "Example.com");
        assert(field(4) == "/a/c" && get_le(element + 64, 2) == 443);
        // Default ports, mailto (opaque), IPv6, bad ports.
        assert(invoke(S::http_uri_parse, {0x11600, path("HTTP://h/", 0x11400), 0x11700, 0, 256}) == 0);
        assert(memory.read(0x11600, element, 80) && get_le(element + 64, 2) == 80 && field(4) == "/");
        assert(invoke(S::http_uri_parse, {0x11600, path("mailto:a@b.c", 0x11400), 0x11700, 0, 256}) == 0);
        assert(memory.read(0x11600, element, 80) && element[0] == 1 && field(1) == "a" && field(3) == "b.c");
        assert(invoke(S::http_uri_parse, {0x11600, path("http://[::1]:8080/p", 0x11400), 0x11700, 0, 256}) == 0);
        assert(memory.read(0x11600, element, 80) && field(3) == "::1" && get_le(element + 64, 2) == 8080);
        assert(invoke(S::http_uri_build, {0x11800, 0, 256, 0x11600, http::with_all}) == 0 && text(0x11800) == "http://[::1]:8080/p");
        assert(invoke(S::http_uri_parse, {0x11600, path("http://h:99999/", 0x11400), 0x11700, 0, 256}) == http::invalid_url);
        assert(invoke(S::http_uri_parse, {0x11600, path("http://h:80x", 0x11400), 0x11700, 0, 256}) == http::invalid_url);
        assert(invoke(S::http_uri_parse, {0x11600, 0, 0x11700, 0, 256}) == http::invalid_url);
        // Escapes, sizes asked with no output.
        const uint64_t raw = path("a b/\xc3\xbc~", 0x11400);
        assert(invoke(S::http_uri_escape, {0, 0x11500, 0, raw}) == 0 && u64(0x11500) == 16);
        assert(invoke(S::http_uri_escape, {0x11800, 0, 15, raw}) == http::out_of_memory);
        assert(invoke(S::http_uri_escape, {0x11800, 0, 16, raw}) == 0 && text(0x11800) == "a%20b%2F%C3%BC~");
        assert(invoke(S::http_uri_unescape, {0x11800, 0x11500, 64, path("a%20b%2f%zz%4", 0x11400)}) == 0);
        assert(text(0x11800) == "a b/%zz%4" && u64(0x11500) == 10 && invoke(S::http_uri_unescape, {0x11800, 0, 64, 0}) == http::invalid_value);
        // Dot segments of an absolute path; any other path as is.
        assert(invoke(S::http_uri_sweep, {0x11800, path("/a/b/../../../c/./d/.", 0x11400), 22}) == 0 && text(0x11800) == "/c/d/");
        assert(invoke(S::http_uri_sweep, {0x11800, path("x/../y", 0x11400), 7}) == 0 && text(0x11800) == "x/../y");
        assert(invoke(S::http_uri_sweep, {0x11800, path("/a/b", 0x11400), 3}) == 0 && text(0x11800) == "/a"); // size bounds the source
        assert(invoke(S::http_uri_sweep, {0, 0x11400, 3}) == http::invalid_value && invoke(S::http_uri_sweep, {0, 0, 0}) == 0);
        // References resolved against a base (RFC 3986 section 5.2).
        const uint64_t base = path("http://h.com/dir/page.html?q", 0x11300);
        auto merged = [&](const char* relative) {
            const int64_t r = invoke(S::http_uri_merge, {0x11800, base, path(relative, 0x11400), 0x11500, 256, 0});
            assert(r == 0 && u64(0x11500) == text(0x11800).size() + 1);
            return text(0x11800);
        };
        assert(merged("../img/a.png") == "http://h.com/img/a.png" && merged("other.html") == "http://h.com/dir/other.html");
        assert(merged("//cdn.net/x") == "http://cdn.net/x" && merged("https://z.org/") == "https://z.org/");
        assert(merged("?k=v") == "http://h.com/dir/page.html?k=v" && merged("#f") == "http://h.com/dir/page.html?q#f");
        assert(merged("/top/./x") == "http://h.com/top/x");
        assert(invoke(S::http_uri_merge, {0x11800, base, path("x", 0x11400), 0x11500, 4, 0}) == http::out_of_memory);
        assert(invoke(S::http_uri_merge, {0, base, path("x", 0x11400), 0, 0, 0}) == http::invalid_value);
        // A status line: the bytes up to its '\n', the reason as the firmware gives it.
        const char status[] = "HTTP/1.1 404 Not Found\r\nServer: x\r\n";
        assert(memory.write(0x11400, status, sizeof status - 1));
        uint8_t stack[16]{};
        put_le(stack, 8, 0x11e40, 8);
        assert(memory.write(0x11e00, stack, sizeof stack));
        PS4KernelCall line{0x11400, sizeof status - 1, 0x11e10, 0x11e14, 0x11e18, 0x11e20, 0x11e00};
        assert(invoke(S::http_parse_status, line) == 24);
        uint8_t got[64]{};
        assert(memory.read(0x11e10, got, sizeof got) && get_le(got, 4) == 1 && get_le(got + 4, 4) == 1 && get_le(got + 8, 4) == 404);
        assert(get_le(got + 16, 8) == 0x11400 + 12 && get_le(got + 48, 8) == 10);
        line.rsi = 12; // no '\n'
        assert(invoke(S::http_parse_status, line) == http::parse_invalid_response);
        assert(memory.write(0x11400, "HTTX/1.1 200 OK\n", 16));
        line.rsi = 16;
        assert(invoke(S::http_parse_status, line) == http::parse_invalid_response);
        line.r9 = 0;
        assert(invoke(S::http_parse_status, line) == http::parse_invalid_value);
        // Header fields: any case, at a line's start, folded lines kept, "\r" left out.
        const char header[] = "Content-Type: text/html\r\nX-Long:  a\r\n b\r\ncontent-length: 42\r\nEmpty:\r\nTail: end";
        assert(memory.write(0x11400, header, sizeof header - 1));
        auto look = [&](const char* name) {
            return invoke(S::http_parse_header, {0x11400, sizeof header - 1, path(name, 0x11300), 0x11e20, 0x11e28});
        };
        assert(look("Content-Length") == 61 && u64(0x11e20) == 0x11400 + 57 && u64(0x11e28) == 2);
        assert(look("x-long") == 41 && u64(0x11e20) == 0x11400 + 34 && u64(0x11e28) == 5);
        assert(look("Empty") == 0 && u64(0x11e20) == 0 && u64(0x11e28) == 0);
        assert(look("Tail") == int64_t(sizeof header - 1) && u64(0x11e28) == 3);
        assert(look("Type") == http::parse_not_found && look("Missing") == http::parse_not_found);
        assert(invoke(S::http_parse_header, {0x11400, sizeof header - 1, 0, 0x11e20, 0x11e28}) == http::parse_invalid_value);
    }
    // sceImeDialog: accepted at once with the game's text, its placeholder, or "Player".
    {
        assert(resolve_libkernel("NUeBrN7hzf0", "libSceImeDialog", "libSceImeDialog", 1) == S::ime_dialog_init);
        assert(resolve_libkernel("bX4H+sxPI-o", "libSceImeDialog", "libSceImeDialog", 1) == S::ime_dialog_abort);
        const uint64_t param = 0x10e00, text = 0x10d00, hint = 0x10c00, result = 0x10ca0;
        auto open = [&](uint32_t limit, uint64_t placeholder, const std::u16string& initial) {
            uint8_t wire[96] = {};
            put_le(wire, 36, limit, 4); put_le(wire, 40, text, 8); put_le(wire, 64, placeholder, 8);
            assert(memory.write(param, wire, sizeof wire));
            std::u16string with = initial; with.push_back(0);
            assert(memory.write(text, with.data(), 2 * with.size()));
            return call(S::ime_dialog_init, param, 0);
        };
        auto typed = [&]() { char16_t out[32] = {}; assert(memory.read(text, out, sizeof out)); return std::u16string(out); };
        assert(call(S::ime_dialog_result, result) == signed32(0x80BC0107U) && call(S::ime_dialog_term) == signed32(0x80BC0107U));
        assert(call(S::ime_dialog_init, 0) == signed32(0x80BC0031U));
        const std::u16string name = u"Name";
        assert(memory.write(hint, name.c_str(), 2 * (name.size() + 1)));
        assert(open(16, hint, u"") == 0 && typed() == u"Name" && call(S::ime_dialog_status) == 2);
        assert(open(16, hint, u"") == signed32(0x80BC0001U)); // busy
        assert(memory.write(result, "0123456789abcdef", 16) && call(S::ime_dialog_result, result) == 0 && value32(result) == 0);
        assert(call(S::ime_dialog_term) == 0 && call(S::ime_dialog_status) == 0);
        assert(open(16, hint, u"Bob") == 0 && typed() == u"Bob" && call(S::ime_dialog_term) == 0);
        assert(open(3, 0, u"") == 0 && typed() == u"Pla");
        assert(call(S::ime_dialog_abort) == 0 && call(S::ime_dialog_result, result) == 0 && value32(result) == 2 && call(S::ime_dialog_term) == 0);
        assert(call(S::ime_dialog_abort) == signed32(0x80BC0105U));
    }
    // HTTP stays unavailable whichever way a connection or request is made.
    for (const char* nid : {"Kiwv9r4IZCc", "tsGVru3hCe8", "rGNm+FjIXKk", "Cnp77podkCU", "6381dWF+xsQ", "qISjDHrxONc", "aCYPMSUIaP8"})
        assert(resolve_libkernel(nid, "libSceHttp", "libSceHttp", 1) == S::net_unavailable);
    // No mouse or keyboard: a disconnected mouse, no key down.
    {
        assert(kernel.invoke(S::mouse_open, {1, 1, 0, 0}) == signed32(0x80DF0001U) && kernel.invoke(S::mouse_open, {1, 0, 2, 0}) == signed32(0x80DF0001U));
        assert(kernel.invoke(S::mouse_open, {1, 0, 0, 0}) == 0 && kernel.invoke(S::mouse_open, {1, 0, 0, 0}) == signed32(0x80DF0004U));
        uint8_t merged = 1;
        assert(memory.write(0x10f80, &merged, 1) && kernel.invoke(S::mouse_open, {1, 0, 1, 0x10f80}) == signed32(0x80DF0004U));
        std::vector<uint8_t> junk(96, 0x77);
        assert(memory.write(0x10f00, junk.data(), junk.size()));
        assert(call(S::mouse_read, 0, 0x10f00, 8) == 1);
        uint8_t mouse[40];
        assert(memory.read(0x10f00, mouse, 40) && mouse[8] == 0 && get_le(mouse + 12, 4) == 0 && get_le(mouse + 16, 4) == 0 && mouse[39] == 0);
        assert(call(S::mouse_read, 0, 0x10f00, 65) == signed32(0x80DF0001U) && call(S::mouse_read, 1, 0x10f00, 1) == signed32(0x80DF0003U));
        assert(call(S::mouse_close, 0) == 0 && call(S::mouse_read, 0, 0x10f00, 1) == signed32(0x80DF0003U));
        assert(call(S::keyboard_open) == 1 && memory.write(0x10f00, junk.data(), junk.size()) && call(S::keyboard_read, 1, 0x10f00) == 0);
        uint8_t keys[96];
        assert(memory.read(0x10f00, keys, 96) && get_le(keys + 16, 4) == 1 && get_le(keys + 20, 4) == 0 && keys[95] == 0);
        assert(call(S::keyboard_read, 2, 0x10f00) == signed32(0x80DA0003U));
        assert(resolve_libkernel("x8qnXqh-tiM", "libSceMouse", "libSceMouse", 1) == S::mouse_read);
    }
    // libSceAudioIn without a microphone: silence, one block per block duration.
    {
        auto open = [&](uint32_t samples, uint32_t rate, uint32_t format) { return kernel.invoke(S::audioin_open, {1, 0, 0, samples, rate, format}); };
        assert(open(0, 48000, 0) == signed32(0x80260102U) && open(256, 44100, 0) == signed32(0x80260103U) && open(256, 48000, 1) == signed32(0x80260106U));
        const auto handle = open(256, 16000, 2); // 16 ms of stereo per block
        assert(handle == 0x30000000);
        std::vector<uint8_t> noise(1024, 0x5a);
        assert(memory.write(0x11000, noise.data(), noise.size()));
        const auto started = std::chrono::steady_clock::now();
        for (int block = 0; block < 4; ++block) assert(call(S::audioin_input, uint64_t(handle), 0x11000) == 256);
        const auto took = std::chrono::steady_clock::now() - started;
        assert(took >= std::chrono::milliseconds(60) && took < std::chrono::milliseconds(1000)); // ~64 ms, not at once
        std::vector<uint8_t> got(1024, 1);
        assert(memory.read(0x11000, got.data(), got.size()) && got == std::vector<uint8_t>(1024, 0));
        assert(call(S::audioin_silent, uint64_t(handle)) == 1 && call(S::audioin_input, uint64_t(handle), 0) == signed32(0x80260105U));
        for (int port = 1; port < 7; ++port) assert(open(128, 48000, 0) == 0x30000000 + port);
        assert(open(128, 48000, 0) == signed32(0x80260107U)); // seven ports
        assert(call(S::audioin_close, uint64_t(handle)) == 0 && call(S::audioin_close, uint64_t(handle)) == signed32(0x80260109U));
        assert(call(S::audioin_input, 0x12345678) == signed32(0x80260101U));
        assert(resolve_libkernel("LozEOU8+anM", "libSceAudioIn", "libSceAudioIn", 1) == S::audioin_input);
    }
    // No save is ever backed up: CheckBackupData and RestoreBackupData find none.
    {
        uint8_t check[24]{};
        assert(memory.write(0x10f00, check, sizeof(check)));
        assert(call(S::save_no_backup, 0x10f00) == signed32(0x809f0000U)); // no directory name
        put_le(check, 16, 0x10f40, 8);
        assert(memory.write(0x10f00, check, sizeof(check)) && memory.write(0x10f40, "SAVE0001", 9));
        assert(call(S::save_no_backup, 0x10f00) == signed32(0x809f0008U) && call(S::save_no_backup, 0) == signed32(0x809f0000U));
        assert(resolve_libkernel("RQOqDbk3bSU", "libSceSaveData", "libSceSaveData", 1) == S::save_no_backup);
    }
    assert(resolve_libkernel("How7B8Oet6k", "libkernel", "libkernel", 1) == S::thread_getname);
    kernel.reset();
    assert(call(S::system_param_int, 1, 0x11900) == 0 && value32(0x11900) == 1);
    // A transfer has no 1 MiB limit: Sleeping Dogs reads its 20 MB shader
    // archive in one sceKernelRead. 2.5 MiB, not a multiple of the host chunk.
    {
        GuestELF big_image;
        auto big_elf = guest_test::elf(40, 2, true);
        guest_test::put(big_elf, 3 << 20, 160, 8);
        assert(big_image.load(big_elf.data(), big_elf.size(), 6) == 0);
        PS4GuestMemory big(big_image);
        PS4Libkernel large(big);
        char dir[] = "/tmp/maxps4-large-XXXXXX";
        assert(::mkdtemp(dir));
        assert(large.mount("/savedata0", dir) == 0);
        auto run = [&](S service, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0) {
            return large.invoke(service, {a, b, c, d});
        };
        const size_t size = (5 << 20) / 2 + 123;
        std::vector<uint8_t> pattern(size), back(size);
        for (size_t i = 0; i < size; ++i) pattern[i] = uint8_t(i * 7 + (i >> 16));
        assert(big.write(0x10000, "/savedata0/large", 17) && big.write(0x20000, pattern.data(), size));
        const auto lfd = run(S::open, 0x10000, 0x602); // RDWR | CREAT | TRUNC.
        assert(lfd >= 0);
        assert(run(S::write, lfd, 0x20000, size) == int64_t(size));
        assert(run(S::lseek, lfd, 0, 0) == 0);
        assert(big.write(0x20000, std::vector<uint8_t>(size).data(), size));
        assert(run(S::read, lfd, 0x20000, size + 4096) == int64_t(size)); // Ends at end of file.
        assert(big.read(0x20000, back.data(), size) && back == pattern);
        assert(run(S::read, lfd, 0x20000, size) == 0);
        assert(run(S::pread, lfd, 0x20000, size - 7, 7) == int64_t(size - 7));
        assert(big.read(0x20000, back.data(), size - 7) && std::memcmp(back.data(), pattern.data() + 7, size - 7) == 0);
        assert(run(S::pwrite, lfd, 0x20000, (2 << 20) + 1, 1) == int64_t((2 << 20) + 1));
        assert(run(S::lseek, lfd, 0, 1) == int64_t(size)); // pwrite preserves the offset.
        assert(run(S::read, lfd, 0x20000, (3 << 20) + 1) == kernel_error(fault)); // Past guest memory.
        assert(run(S::close, lfd) == 0);
        std::filesystem::remove_all(dir);
    }
    std::puts("PS4 writable files, positioned I/O and directory checks passed");
}
