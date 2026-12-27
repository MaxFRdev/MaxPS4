#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
build_dir=$(mktemp -d)
trap 'rm -rf "$build_dir"' EXIT
flags=(-std=c++17 -Wall -Wextra -Werror -pedantic -pthread -I MaxPS4-iOS/Native -fsanitize=address,undefined -fno-omit-frame-pointer)
# The services every test links, compiled once with the tests' own flags
# (each test compiled all five again: the CI job neared its time limit).
objects=() pids=()
for source in maxps4_guest_elf maxps4_ps4_libkernel maxps4_ps4_virtual_memory maxps4_ps4_threads maxps4_ps4_linker; do
  "${CXX:-c++}" "${flags[@]}" -c "MaxPS4-iOS/Native/$source.cpp" -o "$build_dir/$source.o" &
  objects+=("$build_dir/$source.o") pids+=($!)
done
for pid in "${pids[@]}"; do wait "$pid"; done # each one's status: a failed compile stops here
for test in PS4LibkernelTest PS4WritableFilesTest PS4SystemMemoryTimeTest PS4ThreadsTest PS4SyncTest PS4EventQueueTest PS4GraphicsEventTest PS4VideoOutTest PS4UserServiceTest PS4PadTest PS4AudioOutTest PS4GnmTest PS4GnmQueueTest PS4DynamicLinkerTest \
  PS4GuestFrameTest PS4OrbisCPUPreparationTest GuestMemoryRangeTest GuestELFInterpreterTest GuestELFMemoryTest PS4GuestMemoryTest \
  PS4GuestStagingTest PS4StagedCPUAdmissionTest PS4ExecutableImageTest GuestRIPStoreAdmissionTest PS4VirtualMemoryRandomTest PS4HLETimingTest FatalFaultLogTest AppModuleDiscoveryTest PS4AjmTest PS4Audio3dTest PS4FiberTest PS4FontTest PS4SpinTraceTest; do
"${CXX:-c++}" "${flags[@]}" "${objects[@]}" "MaxPS4-iOS/Tests/$test.cpp" -o "$build_dir/$test"
python3 scripts/run-bounded.py 30 "$build_dir/$test.txt" "$build_dir/$test"
done
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -pedantic -c \
  MaxPS4-iOS/Tests/PS4SystemServicesABITest.c -o "$build_dir/services-abi.o"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -pedantic -c \
  MaxPS4-iOS/Tests/PS4GuestMemoryABITest.c -o "$build_dir/memory-abi.o"
