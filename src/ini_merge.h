#pragma once
#include <string>
#include <vector>

namespace bitxr {

// Keeps the user's bitxr.ini up to date with the example file of the installed
// version. A three-way merge, by key:
//   bitxr.ini           the user's settings, every key with its explanation
//   bitxr.ini.base      the example that bitxr.ini was made from
//   bitxr.ini.bak       bitxr.ini as it was before the last merge
//   bitxr.ini.example   in the layer's folder: the installed version's example
// All but the last are in the user's BitXR folder. When the example's contents
// differ from the base (no version number to raise), the new bitxr.ini is the
// example, with the values the user changed put in.

struct IniMerge {
    std::string text;  // the new bitxr.ini
    // "[section] key=value", with what it was where that helps.
    std::vector<std::string> added, updated, kept, dropped;
};

// base: null when unknown; then every value in user is kept.
IniMerge mergeIni(const std::string& user, const std::string* base, const std::string& example);

// Does it, when needed, with the example in exampleDir. No bitxr.ini: it becomes
// the example. Returns lines for the log; empty if there was nothing to do.
// With BITXR_CONFIG set (tests), only if BITXR_INI_EXAMPLE names an example file.
std::vector<std::string> updateIni(const std::wstring& exampleDir);

}  // namespace bitxr
