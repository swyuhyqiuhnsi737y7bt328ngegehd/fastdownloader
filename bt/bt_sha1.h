#pragma once
// fastbt — SHA-1（infohash 与 piece 校验用，自实现以避免额外依赖）。

#include "bt_common.h"

namespace fastbt {

class Sha1 {
public:
    Sha1();
    void update(const void* data, size_t len);
    void final(uint8_t out[kSha1Len]);

    static void hash(const void* data, size_t len, uint8_t out[kSha1Len]) {
        Sha1 ctx;
        ctx.update(data, len);
        ctx.final(out);
    }

private:
    void transform(const uint8_t block[64]);

    uint32_t h_[5];
    uint64_t total_ = 0;
    uint8_t buffer_[64];
    size_t buffer_len_ = 0;
};

}  // namespace fastbt
