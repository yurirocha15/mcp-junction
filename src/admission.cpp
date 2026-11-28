#include "admission.hpp"

namespace junction {

std::optional<Permit> admit(InFlightLimit& global, InFlightLimit& upstream, Refusal* refused) {
    if (!upstream.try_acquire()) {
        if (refused != nullptr) {
            *refused = Refusal::eUpstream;
        }
        return std::nullopt;
    }
    if (!global.try_acquire()) {
        upstream.release();
        if (refused != nullptr) {
            *refused = Refusal::eGlobal;
        }
        return std::nullopt;
    }
    if (refused != nullptr) {
        *refused = Refusal::eNone;
    }
    return std::optional<Permit>(std::in_place, global, upstream);
}

}  // namespace junction
