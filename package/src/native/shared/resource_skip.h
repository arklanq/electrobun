#pragma once

#include <cstddef>
#include <cstdint>

namespace electrobun {

// The work of CefResourceHandler::Skip() for a response that is whole in memory.
// CEF calls it when a request has a Range header, for example when a media
// element seeks, and then reads the rest of the response from `offset`. The
// length the response reports has to be `size - offset`.
//
// A successful skip never reports 0 bytes, because CEF would wait for its
// callback. A range that starts at the end or past it fails.
inline bool skipResourceBytes(size_t size, size_t& offset, int64_t bytesToSkip, int64_t& bytesSkipped) {
    if (bytesToSkip <= 0 || offset >= size || static_cast<uint64_t>(bytesToSkip) >= size - offset) {
        bytesSkipped = -2; // net::ERR_FAILED
        return false;
    }
    offset += static_cast<size_t>(bytesToSkip);
    bytesSkipped = bytesToSkip;
    return true;
}

} // namespace electrobun
