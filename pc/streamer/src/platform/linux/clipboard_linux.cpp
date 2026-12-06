#include "input/clipboard.h"

namespace rcs::clipboard {

uint64_t SequenceNumber() { return 0; }
bool ReadText(std::string& out) {
    out.clear();
    return false;
}
bool WriteText(const std::string&) { return false; }

}  // namespace rcs::clipboard
