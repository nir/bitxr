// Which aircraft is flown in DCS, and the controller buttons its "COMM Push to
// talk (VOIP)" is bound to. Read only, from two things DCS writes by itself:
//   Saved Games\DCS\Logs\dcs.log        the aircraft, at each spawn
//   Saved Games\DCS\Config\Input\...    the bindings, as changed in its controls
#pragma once
#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace bitxr {

// "Left Y" held first, then "Right stick click".
struct ButtonCombo {
    std::vector<std::string> modifiers;
    std::string button;
    bool operator==(const ButtonCombo&) const = default;
};

struct DcsBinding {
    enum State : uint32_t {
        kNoAircraft,
        kBound,
        kNotBound,
    };
    std::string aircraft;  // as DCS calls it, such as SpitfireLFMkIXCW
    std::string profile;   // the same for all variants that share bindings: SpitfireLFMkIX
    State state = kNoAircraft;
    std::vector<ButtonCombo> combos;  // any of them; empty unless kBound
    std::string text;                 // the combos, for people
    bool operator==(const DcsBinding&) const = default;
};

// Follows both. Does file I/O: not for the app's frame threads.
class DcsWatcher {
public:
    // True when 'current' changed.
    bool poll();
    const DcsBinding& current() const { return cur_; }

private:
    void readLog();
    bool readBinding(DcsBinding& b) const;  // false: a file is being written, try again

    std::wstring dir_;  // Saved Games\DCS
    std::string aircraft_, rest_;
    uint64_t pos_ = 0;
    std::vector<uint64_t> stamps_;
    bool read_ = false;
    DcsBinding cur_;
};

}  // namespace bitxr
