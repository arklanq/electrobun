#include "resource_skip.h"

#include <cassert>
#include <cstdint>
#include <limits>

using electrobun::skipResourceBytes;

static void expectSkip(size_t size, size_t offset, int64_t bytes, size_t expectedOffset) {
    int64_t skipped = 0;
    assert(skipResourceBytes(size, offset, bytes, skipped));
    assert(skipped == bytes);
    assert(offset == expectedOffset);
}

static void expectFailure(size_t size, size_t offset, int64_t bytes) {
    const size_t before = offset;
    int64_t skipped = 0;
    assert(!skipResourceBytes(size, offset, bytes, skipped));
    assert(skipped < 0);
    assert(offset == before);
}

int main() {
    expectSkip(100, 0, 1, 1);
    expectSkip(100, 0, 99, 99);
    expectSkip(100, 40, 10, 50);

    expectFailure(100, 0, 100);
    expectFailure(100, 0, std::numeric_limits<int64_t>::max());
    expectFailure(100, 60, 40);
    expectFailure(100, 100, 1);
    expectFailure(100, 0, 0);
    expectFailure(100, 0, -1);
    expectFailure(0, 0, 1);
    return 0;
}
