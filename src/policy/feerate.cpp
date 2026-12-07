#include <policy/feerate.h>

#include <algorithm>

CFeeRate::CFeeRate(const CAmount& nFeePaid, uint32_t num_bytes)
{
    const int64_t nSize{num_bytes};

    if (nSize > 0) {
        nSatoshisPerK = nFeePaid * 1000 / nSize;
    } else {
        nSatoshisPerK = 0;
    }
}

CAmount CFeeRate::GetFee(int64_t num_bytes) const
{
    // A negative size means the size could not be determined. Clamp it to 0
    // instead of letting it wrap around and produce a nonsensical fee.
    const int64_t nSize{std::max<int64_t>(num_bytes, 0)};
    return (nSatoshisPerK * nSize + 999) / 1000;
}
