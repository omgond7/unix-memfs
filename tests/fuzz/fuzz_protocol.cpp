// libFuzzer entry point. Build with: make fuzz   (needs a clang with the fuzzer runtime)
#include "fuzz_target.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    minifs_fuzz::fuzz_one(data, size);
    return 0;
}
