// SPDX-License-Identifier: 0BSD
// Resort Map View Tweaks v1.9.1, a plugin for Ski-E-O.
//
// Changes how the game's Resort Map looks and what it tells: bowls as lines or tinted
// areas, names along their trails, hubs, lifts and peaks, the legend, the easiest way
// down, the look of the terrain and the sky, and the map's views and panels.
// It hooks the game's own map functions and only changes what they draw, never the
// resort. The options are in ResortMapViewTweaks.ini; Scripts/main.lua adds them to the
// game's settings menu.

#include <Windows.h>
#include <intrin.h>
#include <MinHook.h>
#include <Mod/CppUserModBase.hpp>
#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Unreal/UObject.hpp>
#include <Unreal/FText.hpp>
#include <Unreal/FString.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/UObjectArray.hpp>
#include <Unreal/Hooks/Hooks.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>

#include <algorithm>
#include <array>
#include <bitset>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numbers>
#include <numeric>
#include <optional>
#include <queue>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

// Functions of the game without which the mod does nothing, found by their code.
struct ResolvedNativeFunctions {
    std::uintptr_t generator = 0;
    std::uintptr_t paintLine = 0;
    std::uintptr_t installMapStrokes = 0;
    std::uintptr_t fullMapRebuild = 0;
    std::uintptr_t addMapLabel = 0;
};

// The game's executable code, and how often each byte value occurs in a sample of it.
struct CodeSpan { const std::uint8_t* start; std::size_t length; };
std::vector<CodeSpan> g_codeSpans;
std::array<std::uint32_t, 256> g_codeBytes{};
std::uintptr_t g_moduleBase = 0;

// The style of option rows in the settings menu. When the game makes one, it copies two
// palette flags, which its reflection data does not have, from the menu and then runs a
// function that builds the blue (title screen) or gold (in-game) style. The Lua script
// calls into this DLL so that the rows it adds get exactly that.
constexpr std::size_t kSpinnerPaletteFlagOffset = 0x1a10;  // USkiComboBoxString
constexpr std::size_t kSpinnerRowFlagOffset = 0x1f90;      // USpinnerOptionRow
constexpr std::size_t kSpinnerRowMinimumSize = 0x1f98;
using SpinnerStyleFn = void(__fastcall*)(std::uintptr_t spinner);
SpinnerStyleFn g_spinnerStyle = nullptr;
RC::Unreal::UClass* g_spinnerRowClass = nullptr;

// The map's data. Its list of trails, bowls and lifts has records of 144 bytes: shape
// +0x00 (1 = lift), ID +0x08, points +0x18, closed line +0x28, place of the name +0x30.
constexpr int kMaxSourceRecords = 512;
constexpr std::size_t kSourceRecordBytes = 144;
constexpr std::size_t kSourceRecordIdOffset = 0x08;
constexpr std::size_t kSourceRecordPointsOffset = 0x18;
constexpr std::size_t kSourceRecordRingOffset = 0x28;
constexpr std::size_t kSourceRecordNameOffset = 0x48;
constexpr std::size_t kSourceRecordDifficultyOffset = 0x58;
constexpr std::size_t kSourceRecordClosedOffset = 0x73; // the trail is not open to skiers
constexpr std::size_t kSourceRecordParkOffset = 0x80;   // not 0 for a terrain park
constexpr std::size_t kSourceContextBytes = 192; // as much of it as the generator reads
constexpr std::size_t kSourceRecordsOffset = 0x70; // where that list is
// Its list of hubs: ID, corners of the box around it, IDs of its lifts, name.
constexpr std::size_t kHubRecordsOffset = 0x80, kHubRecordBytes = 0x88;
constexpr std::size_t kHubBoxOffset = 0x10, kHubLiftsOffset = 0x48, kHubNameOffset = 0x78;
// Fields of the map widget.
constexpr std::uintptr_t kMapLabelCanvasOffset = 0x520;
constexpr std::uintptr_t kMapStrokeLayerOffset = 0x528;
constexpr std::uintptr_t kMapPlacedLabelsOffset = 0x538;
constexpr std::uintptr_t kMapFaceCountOffset = 0x5DC, kMapFaceOffset = 0x5E0; // the sides to see the resort from
constexpr int kMaxCenterlineBowlPoints = 512;
constexpr int kCenterlineSlices = 32;

// How bowls are drawn: as a line down the middle, only as a name, or as a tinted area.
enum class StrokeStyle { Solid, Dashed, Hidden, SoftShaded, Hatched };
enum class TextStyle { Default, Inverted, WhitePlate };
TextStyle g_textStyle = TextStyle::Default;
// The engine takes linear colours; the INI has them as sRGB hex.
std::array<float, 4> g_lightColor{1.f, 1.f, 1.f, 1.f}; // #FFFFFF, as the game's lift names
std::array<float, 4> g_darkColor{0.019382f, 0.019382f, 0.024158f, 1.f}; // #26262B
std::filesystem::path g_modDirectory;
bool g_debugEnabled = false; // the INI's debug: whether to write a log
// How bowl labels are recognised: by their place in the map's data, or by the text on them.
bool g_labelsByIndex = true;

// Builds the whole map; its labels are styled after it.
using FullMapRebuildFn = double(__fastcall*)(std::uintptr_t,
                                             std::uintptr_t,
                                             std::uintptr_t);
FullMapRebuildFn g_originalFullMapRebuild = nullptr;
// Adds a label to the map.
using AddMapLabelFn = std::uintptr_t(__fastcall*)(std::uintptr_t panel, std::uintptr_t child);
AddMapLabelFn g_originalAddMapLabel = nullptr;
// Hands the finished lines to the widget that paints them.
using InstallMapStrokesFn = std::uintptr_t(__fastcall*)(std::uintptr_t mapWidget,
                                                        std::uintptr_t generatedStrokes);
InstallMapStrokesFn g_originalInstallMapStrokes = nullptr;

// The engine's widget classes and functions; all there once g_layout is ready.
RC::Unreal::UClass* g_textBlockClass = nullptr;
RC::Unreal::UClass* g_panelWidgetClass = nullptr;
RC::Unreal::UClass* g_canvasPanelClass = nullptr;
RC::Unreal::UClass* g_canvasSlotClass = nullptr;
RC::Unreal::UClass* g_borderClass = nullptr;
RC::Unreal::UClass* g_contentWidgetClass = nullptr;
RC::Unreal::UFunction* g_getParentFn = nullptr;
RC::Unreal::UFunction* g_canvasAddChildFn = nullptr;
RC::Unreal::UFunction* g_setContentFn = nullptr;
RC::Unreal::UFunction* g_borderSetBrushFn = nullptr;
RC::Unreal::UFunction* g_borderSetPaddingFn = nullptr;
RC::Unreal::UFunction* g_panelRemoveChildFn = nullptr;
RC::Unreal::UFunction* g_canvasSlotSetLayoutFn = nullptr;
RC::Unreal::UFunction* g_canvasSlotSetAutoSizeFn = nullptr;
RC::Unreal::UFunction* g_canvasSlotSetZOrderFn = nullptr;
RC::Unreal::UFunction* g_setFontFn = nullptr;
RC::Unreal::UFunction* g_setColorFn = nullptr;
RC::Unreal::UFunction* g_getChildrenCountFn = nullptr;
RC::Unreal::UFunction* g_getChildAtFn = nullptr;

// Where the engine's widgets, fonts and brushes keep what is changed here, from its
// reflection data. Labels and panels are left alone unless all of it was found.
struct EngineLayout {
    bool ready = false;
    std::size_t widgetSlot = 0;         // UWidget::Slot
    std::size_t slotLayout = 0;         // UCanvasPanelSlot::LayoutData
    std::size_t slotLayoutSize = 0;
    std::size_t slotAutoSize = 0;       // UCanvasPanelSlot::bAutoSize
    std::size_t slotZOrder = 0;         // UCanvasPanelSlot::ZOrder
    std::size_t fontSize = 0;           // FSlateFontInfo
    std::size_t fontOutlineSize = 0;    // Font.OutlineSettings.OutlineSize
    std::size_t fontOutlineColor = 0;   // Font.OutlineSettings.OutlineColor
    std::size_t brushSize = 0;          // FSlateBrush
    std::size_t brushTintColor = 0;     // Brush.TintColor.SpecifiedColor
    std::size_t brushTintRule = 0;      // Brush.TintColor.ColorUseRule
    std::size_t brushDrawAs = 0;        // Brush.DrawAs
    std::size_t brushCornerRadii = 0;   // Brush.OutlineSettings.CornerRadii
    std::size_t brushCornerRadiiSize = 0;
    std::size_t brushOutlineWidth = 0;  // Brush.OutlineSettings.Width
};
EngineLayout g_layout{};
StrokeStyle g_strokeStyle = StrokeStyle::Hatched;
int g_trailNamePosition = 2; // 0 = default, 1 = along trail, 2 = curved
constexpr int kNamesCurved = 2;
double g_dashLength = 7.0;
double g_gapLength = 15.0;
constexpr int kMaximumDashesPerStroke = 256;
std::bitset<kMaxSourceRecords> g_drawnBowls; // the bowls whose lines are this mod's, by record index
std::uintptr_t g_mapStrokeLayer = 0;

// Paints one line of a widget.
using PaintLineFn = void(__fastcall*)(std::uintptr_t, std::uintptr_t,
                                       std::uintptr_t, std::uintptr_t,
                                       std::uintptr_t, float, float, unsigned char);
PaintLineFn g_originalPaintLine = nullptr;

struct Vector2D {
    double x, y;
    bool operator==(const Vector2D&) const = default;
};
static_assert(sizeof(Vector2D) == 16);
using PathView = std::span<const Vector2D>; // a polyline that is stored elsewhere
constexpr double kDegrees = 180.0 / std::numbers::pi; // in a radian
float degrees(double radians) { return static_cast<float>(radians * kDegrees); }
double distance(const Vector2D& a, const Vector2D& b) {
    const double x = b.x - a.x, y = b.y - a.y;
    return std::sqrt(x * x + y * y);
}
struct LabelBox {
    double left, top, right, bottom;
    bool operator==(const LabelBox&) const = default;
};
bool overlap(const LabelBox& a, const LabelBox& b) {
    return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
}
LabelBox joined(const LabelBox& a, const LabelBox& b) {
    return {std::min(a.left, b.left), std::min(a.top, b.top),
            std::max(a.right, b.right), std::max(a.bottom, b.bottom)};
}
constexpr LabelBox kNoBox{1e18, 1e18, -1e18, -1e18}; // joined with a box, it is that box

bool index_is_replaced_bowl(std::int32_t index) {
    return index >= 0 && index < kMaxSourceRecords && g_drawnBowls[static_cast<std::size_t>(index)];
}

// Makes the map's lines as seen by the camera from the map's data.
using GeneratorFn = unsigned char(__fastcall*)(std::uintptr_t mapWidget,
                                                std::uintptr_t sourceContext,
                                                unsigned char rebuildMode,
                                                std::uintptr_t output);
GeneratorFn g_originalGenerator = nullptr;
std::mutex g_logMutex;

struct ArrayHeader {
    std::uintptr_t data;
    std::int32_t num;
    std::int32_t max;
    bool operator==(const ArrayHeader&) const = default;
};
static_assert(sizeof(ArrayHeader) == 16);
// A list of this mod's own for the game to read.
template <typename T>
ArrayHeader array_header(const std::vector<T>& values) {
    const auto count = static_cast<std::int32_t>(values.size());
    return {reinterpret_cast<std::uintptr_t>(values.data()), count, count};
}

struct Vector3D {
    double x, y, z;
    bool operator==(const Vector3D&) const = default;
};
static_assert(sizeof(Vector3D) == 24);

// Copies memory of the game. False if it cannot be read or written.
bool safe_copy(void* dst, const void* src, std::size_t byteCount) noexcept {
    if (!dst || !src) return false;
    __try {
        std::memcpy(dst, src, byteCount);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template<class T>
bool read_at(std::uintptr_t address, T& out) noexcept {
    if (address == 0) return false;
    return safe_copy(&out, reinterpret_cast<const void*>(address), sizeof(T));
}

// Whether memory of the game still holds the bytes that were copied from it earlier.
bool same_bytes(const void* copy, std::uintptr_t address, std::size_t byteCount) noexcept {
    if (!address) return false;
    __try {
        return std::memcmp(copy, reinterpret_cast<const void*>(address), byteCount) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// A list of the game that has from 1 to `most` entries, or else an empty one.
ArrayHeader read_list(std::uintptr_t address, std::int32_t most) {
    ArrayHeader list{};
    if (!read_at(address, list) || !list.data || list.num < 1 || list.num > most || list.max < list.num) return {};
    return list;
}

// The trails, bowls and lifts in the map's data.
ArrayHeader source_records(std::uintptr_t sourceContext) {
    return read_list(sourceContext ? sourceContext + kSourceRecordsOffset : 0, kMaxSourceRecords);
}
std::uintptr_t source_record(const ArrayHeader& records, std::int32_t index) {
    return records.data + static_cast<std::size_t>(index) * kSourceRecordBytes;
}

// The points of such a record; none if they cannot be read.
std::vector<Vector3D> record_points(std::uintptr_t record) {
    const ArrayHeader list = read_list(record + kSourceRecordPointsOffset, 16384);
    std::vector<Vector3D> points(static_cast<std::size_t>(list.num));
    if (!safe_copy(points.data(), reinterpret_cast<const void*>(list.data), points.size() * sizeof(Vector3D)))
        points.clear();
    return points;
}

ArrayHeader hub_records(std::uintptr_t sourceContext) {
    return read_list(sourceContext ? sourceContext + kHubRecordsOffset : 0, 1024);
}
std::uintptr_t hub_record(const ArrayHeader& records, std::int32_t index) {
    return records.data + static_cast<std::size_t>(index) * kHubRecordBytes;
}

void dll_location_anchor() { volatile int n = 1; (void)n; }
std::filesystem::path resolve_mod_folder() {
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&dll_location_anchor), &mod)) return {};
    wchar_t filename[32768]{};
    const DWORD n = GetModuleFileNameW(mod, filename, 32768);
    if (n == 0 || n >= 32768) return {};
    // mods/ResortMapBowlTweaks/dlls/main.dll -> mods/ResortMapBowlTweaks/
    return std::filesystem::path(filename).parent_path().parent_path();
}

std::filesystem::path output_path(const wchar_t* filename) {
    if (g_modDirectory.empty()) g_modDirectory = resolve_mod_folder();
    if (g_modDirectory.empty()) return {};
    const auto folder = g_modDirectory / L"logs";
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    if (error) return {};
    return folder / filename;
}

void write_status(const std::string& message) {
    if (!g_debugEnabled) return;
    const auto path = output_path(L"ResortMapViewTweaks.log");
    if (path.empty()) return;
    std::lock_guard<std::mutex> guard(g_logMutex);
    std::ofstream out(path, std::ios::app);
    if (out) out << message << '\n';
}

bool is_executable_address(const void* ptr) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD)) return false;
    const DWORD basicProtection = mbi.Protect & 0xff;
    return basicProtection == PAGE_EXECUTE || basicProtection == PAGE_EXECUTE_READ ||
           basicProtection == PAGE_EXECUTE_READWRITE || basicProtection == PAGE_EXECUTE_WRITECOPY;
}

std::string hex(std::size_t value) {
    std::ostringstream text;
    text << "0x" << std::hex << value;
    return text.str();
}

std::string ascii(std::wstring_view text) {
    std::string result;
    for (const wchar_t c : text) result.push_back(c < 128 ? static_cast<char>(c) : '?');
    return result;
}

// --- Looking things up in the engine ---------------------------------------------
// The engine describes its own and the game's classes, properties and functions. What it
// does not have, or has with another size than expected here, is not used.

// Something by its path; null if there is none.
template <typename Type = RC::Unreal::UObject>
Type* find_object(const wchar_t* path) {
    return RC::Unreal::UObjectGlobals::StaticFindObject<Type*>(nullptr, nullptr, path);
}
RC::Unreal::UClass* find_class(const wchar_t* path) { return find_object<RC::Unreal::UClass>(path); }

// Size of a function's parameters, including its return value.
std::size_t parameter_bytes(RC::Unreal::UFunction* fn) {
    std::size_t end = 0;
    for (RC::Unreal::FProperty* property : RC::Unreal::TFieldRange<RC::Unreal::FProperty>(
             fn, RC::Unreal::EFieldIterationFlags::IncludeDeprecated))
        end = std::max(end, static_cast<std::size_t>(property->GetOffset_Internal() +
                                                     property->GetSize()));
    return end;
}

// A function whose parameters have this size, or null.
RC::Unreal::UFunction* find_function(const wchar_t* path, std::size_t bytes) {
    auto* found = find_object<RC::Unreal::UFunction>(path);
    const std::size_t size = found ? parameter_bytes(found) : 0;
    if (found && size == bytes) return found;
    write_status("LOOKUP: " + ascii(path) + (found ? " takes " + std::to_string(size) + " bytes, not " +
                                                     std::to_string(bytes) : " not found"));
    return nullptr;
}

// Where a class or struct keeps a property of this size (0 = any). False if it has none.
bool find_offset(RC::Unreal::UStruct* owner, const wchar_t* name, std::size_t size, std::size_t& offset) {
    auto* property = owner ? owner->GetPropertyByNameInChain(name) : nullptr;
    if (!property || (size && static_cast<std::size_t>(property->GetSize()) != size)) {
        write_status("LOOKUP: property " + ascii(name) + (property ? " has another size" : " not found"));
        return false;
    }
    offset = static_cast<std::size_t>(property->GetOffset_Internal());
    return true;
}
bool find_offset(const wchar_t* owner, const wchar_t* name, std::size_t size, std::size_t& offset) {
    return find_offset(find_object<RC::Unreal::UStruct>(owner), name, size, offset);
}

RC::Unreal::FBoolProperty* find_flag(RC::Unreal::UStruct* owner, const wchar_t* name) {
    return owner ? RC::Unreal::CastField<RC::Unreal::FBoolProperty>(owner->GetPropertyByNameInChain(name)) : nullptr;
}

// --- Finding the game's functions --------------------------------------------------
// Those are found by their code. "??" in a signature stands for a byte that differs
// between builds, such as part of an address.
struct SignatureByte { std::uint8_t value; bool wildcard; };

bool parse_code_signature(const char* pattern, std::vector<SignatureByte>& result) {
    std::istringstream in(pattern);
    for (std::string token; in >> token;) {
        std::uint8_t value = 0;
        const bool wildcard = token == "??";
        const char* end = token.data() + token.size();
        if (!wildcard && (token.size() != 2 || std::from_chars(token.data(), end, value, 16).ptr != end)) return false;
        result.push_back({value, wildcard});
    }
    return result.size() >= 16 && !result.front().wildcard;
}

// The address of the only function with this signature. The game has far more code than
// can be compared byte by byte: only places with the signature's rarest byte are.
bool resolve_unique_signature(const char* name, const char* pattern, std::uintptr_t& address) {
    std::vector<SignatureByte> signature;
    if (!parse_code_signature(pattern, signature)) {
        write_status(std::string("ERROR: Invalid signature: ") + name);
        return false;
    }
    std::size_t rarest = 0;
    for (std::size_t i = 1; i < signature.size(); ++i)
        if (!signature[i].wildcard && g_codeBytes[signature[i].value] < g_codeBytes[signature[rarest].value])
            rarest = i;
    int matches = 0;
    const std::uint8_t* located = nullptr;
    for (const auto& span : g_codeSpans) {
        if (span.length < signature.size()) continue;
        const auto* end = span.start + (span.length - signature.size()) + rarest + 1;
        for (const auto* at = span.start + rarest; matches < 2; ++at) {
            at = std::find(at, end, signature[rarest].value);
            if (at == end) break;
            if (!std::equal(signature.begin(), signature.end(), at - rarest,
                            [](const SignatureByte& expected, std::uint8_t byte) {
                                return expected.wildcard || expected.value == byte; })) continue;
            ++matches;
            located = at - rarest;
        }
    }
    if (matches != 1 || !is_executable_address(located)) {
        write_status(std::string("WARNING: ") + (matches ? "More than one match" : "No match") +
                     " in the game's code for " + name);
        return false;
    }
    address = reinterpret_cast<std::uintptr_t>(located);
    write_status(std::string("Found ") + name + " at +" + hex(address - g_moduleBase));
    return true;
}

// Whether the first `window` bytes of a function contain these instructions.
bool code_contains(std::uintptr_t function, std::size_t window, std::initializer_list<std::uint8_t> bytes) {
    std::vector<std::uint8_t> code(window);
    return safe_copy(code.data(), reinterpret_cast<const void*>(function), code.size()) &&
           std::search(code.begin(), code.end(), bytes.begin(), bytes.end()) != code.end();
}

// The function called at `address`, which has to be a direct call.
std::uintptr_t called_function(std::uintptr_t address) {
    std::array<std::uint8_t, 5> code{};
    if (!read_at(address, code) || code[0] != 0xE8) return 0;
    std::int32_t distance = 0;
    std::memcpy(&distance, code.data() + 1, sizeof(distance));
    const auto target = address + code.size() + static_cast<std::intptr_t>(distance);
    return is_executable_address(reinterpret_cast<const void*>(target)) ? target : 0;
}

bool g_faceListsKnown = false; // the label lists of the map's faces are where expected

// Whether the game keeps its map data where this plugin reads it: the instructions that
// show the offsets and record sizes have to be there.
bool validate_native_layout_evidence(const ResolvedNativeFunctions& f) {
    const auto require = [](const char* name, std::uintptr_t function, std::size_t window,
                            std::initializer_list<std::uint8_t> bytes) {
        if (code_contains(function, window, bytes)) return true;
        write_status(std::string("WARNING: Not as expected in the game's code: ") + name);
        return false;
    };
    // Lists of labels per face. Only the hub and lift names in sight depend on these.
    g_faceListsKnown =
        require("current_face+0xB0", f.fullMapRebuild, 0x380, {0x48,0x63,0x87,0xB0,0x00,0x00,0x00}) &&
        require("faces+0xA0", f.fullMapRebuild, 0x380, {0x4C,0x03,0xB7,0xA0,0x00,0x00,0x00}) &&
        require("face_items+0x40", f.fullMapRebuild, 0x1000,
                {0x49,0x63,0x4E,0x48,0x48,0x89,0x45,0x20,0x49,0x8B,0x46,0x40}) &&
        require("face_areas+0x50", f.fullMapRebuild, 0x1000, {0x4C,0x8B,0x68,0x50,0x48,0x63,0x40,0x58});
    return
        // The list of trails, bowls and lifts: its place, record size, points and closed flag.
        // Records of 144 bytes: lea rcx,[rax+rax*8]; shl rcx,4.
        require("source_context+0x70", f.generator, 0x580, {0x4C,0x8D,0x6B,0x70}) &&
        require("geometry_stride_144", f.generator, 0x580,
                {0x48,0x8D,0x0C,0xC0,0x8B,0x46,0x08,0x48,0xC1,0xE1,0x04}) &&
        require("geometry_points+0x18", f.generator, 0x580, {0x49,0x8B,0x7D,0x18}) &&
        require("geometry_closed+0x28", f.generator, 0x580, {0x41,0x80,0x7D,0x28,0x00}) &&
        // The map widget's label canvas and placed labels, and the names in that list:
        // lea rax,[rbx+8]; lea rcx,[rbx+0x48] -> FText::ToString on each record.
        require("LabelCanvas+0x520", f.fullMapRebuild, 0x380, {0x49,0x8B,0x8D,0x20,0x05,0x00,0x00}) &&
        require("placement_array+0x538", f.fullMapRebuild, 0x380, {0x4D,0x8D,0x8D,0x38,0x05,0x00,0x00}) &&
        require("placement_stride_104", f.fullMapRebuild, 0x380, {0xB9,0x68,0x00,0x00,0x00}) &&
        require("rebuild_geometry_stride_144", f.fullMapRebuild, 0x380,
                {0x48,0x8D,0x0C,0xC0,0x48,0x03,0xC9}) &&
        require("geometry_name+0x48", f.fullMapRebuild, 0x1000,
                {0x48,0x8D,0x43,0x08,0x48,0x8D,0x4B,0x48}) &&
        // The widget that paints the lines, and its records.
        require("StrokeLayer+0x528", f.installMapStrokes, 0x240, {0x49,0x8B,0x8F,0x28,0x05,0x00,0x00}) &&
        require("installed_stroke_stride_72", f.installMapStrokes, 0x240, {0x48,0x83,0xC7,0x48}) &&
        require("stroke_array+0x328", f.paintLine, 0x900, {0x48,0x8D,0x99,0x28,0x03,0x00,0x00});
}

bool resolve_native_functions(ResolvedNativeFunctions& functions) {
    wchar_t exePath[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0) {
        write_status("ERROR: Unable to determine executable name.");
        return false;
    }
    if (_wcsicmp(std::filesystem::path(exePath).filename().c_str(),
                 L"skieogame.exe") != 0) {
        write_status("ERROR: This DLL targets skieogame.exe only.");
        return false;
    }
    const auto* base = reinterpret_cast<const std::uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE ||
        dos->e_lfanew < 0 || dos->e_lfanew > 4096) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt->FileHeader.NumberOfSections == 0 ||
        nt->FileHeader.NumberOfSections > 96) return false;
    const auto imageSize = static_cast<std::size_t>(nt->OptionalHeader.SizeOfImage);
    const auto* firstSection = IMAGE_FIRST_SECTION(nt);
    if (reinterpret_cast<const std::uint8_t*>(firstSection + nt->FileHeader.NumberOfSections) - base >
        nt->OptionalHeader.SizeOfHeaders) return false;
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        const auto& s = firstSection[i];
        if (!(s.Characteristics & IMAGE_SCN_CNT_CODE) ||
            !(s.Characteristics & IMAGE_SCN_MEM_EXECUTE) ||
            s.VirtualAddress >= imageSize) continue;
        const std::size_t length = std::min<std::size_t>(
            s.Misc.VirtualSize ? s.Misc.VirtualSize : s.SizeOfRawData,
            imageSize - s.VirtualAddress);
        if (length < 64) continue;
        g_codeSpans.push_back({base + s.VirtualAddress, length});
        for (std::size_t at = 0; at < std::min(length, std::size_t{1} << 20); ++at)
            ++g_codeBytes[base[s.VirtualAddress + at]];
    }
    if (g_codeSpans.empty()) {
        write_status("ERROR: Executable code sections not found.");
        return false;
    }
    g_moduleBase = reinterpret_cast<std::uintptr_t>(base);
    struct Target { const char* name; const char* signature; std::uintptr_t* output; };
    const Target targets[] = {
        {"bowl_geometry_generator",
         "40 55 53 56 57 41 54 41 56 41 57 48 8D AC 24 70 FD FF FF "
         "48 81 EC 90 03 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 "
         "E0 01 00 00 48 8B 01 4D 8B E1 4C 89 4D 10 45 0F B6 F8 44 88 44 24 40",
         &functions.generator},
        {"map_stroke_painter",
         "4C 8B DC 55 53 56 57 41 56 49 8D 6B C1 48 81 EC C0 00 00 00 "
         "48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 45 EF 41 83 79 08 02 49 8B F9 "
         "49 8B D8 44 8B F2 48 8B F1",
         &functions.paintLine},
        {"map_stroke_installer",
         "48 89 54 24 10 48 89 4C 24 08 53 55 56 57 41 54 41 55 41 56 "
         "41 57 48 83 EC 58 48 8D 99 48 05 00 00 4C 8B F2 83 7B 0C 00 "
         "4C 8D 63 0C 8B 53 08 4C 8B F9 48 8B 0B",
         &functions.installMapStrokes},
        {"full_map_rebuild",
         "4C 8B DC 55 49 8D AB 28 FB FF FF 48 81 EC D0 05 00 00 "
         "48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 F0 03 00 00 49 89 7B E8 "
         "48 8B FA 4D 89 6B D8 4C 8B E9 4D 89 7B C8 45 33 FF",
         &functions.fullMapRebuild},
        {"label_canvas_attachment",
         "45 33 C0 E9 08 00 00 00 CC CC CC CC CC CC CC CC "
         "40 55 56 57 48 83 EC 60 49 8B E8 48 8B F2 48 8B F9 48 85 D2 "
         "0F 84 ?? ?? ?? ?? 80 B9 88 01 00 00 00",
         &functions.addMapLabel},
    };
    for (const auto& t : targets)
        if (!resolve_unique_signature(t.name, t.signature, *t.output)) return false;
    if (!validate_native_layout_evidence(functions)) return false;
    write_status("The game's map functions are as expected. PE timestamp=" +
                 std::to_string(nt->FileHeader.TimeDateStamp) +
                 ", image size=" + std::to_string(imageSize));
    // CL10101, the build of the game that this version was made for.
    if (nt->FileHeader.TimeDateStamp != 1980085735U || imageSize != 192823296U)
        write_status("WARNING: This is another build of the game than this version was made for.");
    return true;
}

// The function that styles option rows. Without it the rows that the Lua script adds only
// have the style it copied.
void resolve_spinner_style_helper() {
    if (g_codeSpans.empty()) return;
    std::uintptr_t address = 0;
    g_spinnerRowClass = find_class(L"/Script/SkiResortSimulator.SpinnerOptionRow");
    if (!resolve_unique_signature("spinner_style_helper",
            "48 89 5C 24 18 55 56 57 48 8D AC 24 B0 ED FF FF B8 50 13 00 00 "
            "E8 ?? ?? ?? ?? 48 2B E0 48 8B F9 0F 29 B4 24 40 13 00 00",
            address) ||
        // cmp byte ptr [rdi+0x1a10],1: the flag that selects blue or gold.
        !code_contains(address, 0x80, {0x80,0xBF,0x10,0x1A,0x00,0x00,0x01}) || !g_spinnerRowClass ||
        static_cast<std::size_t>(g_spinnerRowClass->GetPropertiesSize()) < kSpinnerRowMinimumSize) {
        write_status("WARNING: The game's style for option rows is unavailable.");
        g_spinnerRowClass = nullptr;
        return;
    }
    g_spinnerStyle = reinterpret_cast<SpinnerStyleFn>(address);
}

bool call_spinner_style(std::uintptr_t spinner) noexcept {
    __try {
        g_spinnerStyle(spinner);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Lua: ResortMapViewTweaks_StyleSpinner(spinnerAddress, referenceAddress) -> bool
// Both arguments come from UObject:GetAddress(), and each has to be exactly a
// USpinnerOptionRow. The reference is one of the game's own rows.
int lua_style_spinner(const RC::LuaMadeSimple::Lua& lua) {
    bool ok = false;
    std::string reason = "unavailable";
    if (lua.get_stack_size() >= 2 && lua.is_integer() && lua.is_integer(2)) {
        const auto spinner = static_cast<std::uintptr_t>(lua.get_integer());
        const auto reference = static_cast<std::uintptr_t>(lua.get_integer());
        const auto expected = reinterpret_cast<std::uintptr_t>(g_spinnerRowClass);
        std::uintptr_t spinnerClass = 0, referenceClass = 0;
        std::uint8_t palette = 0xFF, rowFlag = 0xFF;
        if (!g_spinnerStyle || !expected) {
            reason = "helper_unavailable";
        } else if (!spinner || !reference || spinner == reference ||
                   !read_at(spinner + 0x10, spinnerClass) ||
                   !read_at(reference + 0x10, referenceClass) ||
                   spinnerClass != expected || referenceClass != expected) {
            reason = "not_spinner_rows";
        } else if (!read_at(reference + kSpinnerPaletteFlagOffset, palette) ||
                   !read_at(reference + kSpinnerRowFlagOffset, rowFlag) ||
                   palette > 1 || rowFlag > 1) {
            reason = "reference_flags_invalid";
        } else if (!safe_copy(reinterpret_cast<void*>(spinner + kSpinnerPaletteFlagOffset),
                              &palette, sizeof(palette)) ||
                   !safe_copy(reinterpret_cast<void*>(spinner + kSpinnerRowFlagOffset),
                              &rowFlag, sizeof(rowFlag))) {
            reason = "flag_write_failed";
        } else if (!call_spinner_style(spinner)) {
            reason = "style_helper_exception";
        } else {
            ok = true;
            reason = "styled";
        }
        static int call = 0;
        if (++call <= 16) {
            write_status("Settings spinner style " + std::to_string(call) + ": " + reason +
                         " palette=" + std::to_string(palette) +
                         " row_flag=" + std::to_string(rowFlag));
        }
    }
    lua.set_bool(ok);
    return 1;
}

// --- Settings ------------------------------------------------------------------------
std::string lower_trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Reads a colour as #RRGGBB.
bool parse_colour(std::string_view text, std::array<float, 4>& colour) {
    if (text.starts_with('#')) text.remove_prefix(1);
    std::uint32_t rgb = 0;
    const char* end = text.data() + text.size();
    if (text.size() != 6 || std::from_chars(text.data(), end, rgb, 16).ptr != end) return false;
    for (int i = 0; i < 3; ++i) {
        const float srgb = static_cast<float>((rgb >> (16 - 8 * i)) & 0xFF) / 255.f;
        colour[static_cast<std::size_t>(i)] = srgb <= 0.04045f ? srgb / 12.92f
                                                               : std::pow((srgb + 0.055f) / 1.055f, 2.4f);
    }
    colour[3] = 1.f;
    return true;
}

// The INI that is written if there is none; the same as config/ResortMapViewTweaks.ini.
constexpr char kDefaultSettingsIni[] = R"INI(; ResortMapViewTweaks settings
; Generated automatically if missing. Apply visual changes in Settings > Interface.
; Other settings require a game restart.

[ResortMap]

; painted map: the mod's own look. default: the map as it is without the mod.
; custom: uses the options below, which the other two presets leave out of account.
preset = painted map

; Diagnostic logging (creates logs/ only when enabled).
debug = false

; How the labels of bowls are found: true = by their place in the map's data,
; false = by their exact name.
id_label_style = true

; Bowl style: dashed, solid, hidden, soft shaded, hatched.
; soft shaded: no line; the bowl's area is tinted, with faded edges.
; hatched: like soft shaded, but with diagonal stripes.
lines = hatched

; Used when lines = dashed (dash: 3-30, gap: 4-60).
dash_length = 7
gap_length = 15

; Used when lines = soft shaded or hatched: lemon, sand, violet, pink, teal, white,
; match difficulty.
bowl_area_colour = lemon

; Bowl label appearance: default, inverted, box.
; default: dark text with a light outline.
; inverted: light text with a dark outline.
; box: dark text on a light panel with a dark border.
trail_name_text = default

; Position of all trail names: default, along trail, curved.
; along trail: piste-map style, rotated onto the trail with a gap in the line.
; curved: like along trail, but the names bend with their trail.
trail_name_position = curved

; Colour of all trail names: default, match trail.
trail_name_colour = match trail

; Markers along trails: default, arrows, none.
; arrows: double chevrons pointing downhill instead of difficulty symbols.
trail_markers = arrows

; Trails open for night skiing: default, glow.
night_skiing = glow

; Trails that are not set to be groomed: default, dotted.
ungroomed_trails = default

; Position of lift names: default, along lift.
lift_name_position = along lift

; Closing time beside each lift's name: default, shown.
last_lift_times = shown

; Symbols beside hub altitudes for what is there (tickets, food, ski patrol and so on):
; default, shown.
hub_facilities = shown

; The easiest way down from the hub under the mouse: default, shown.
; shown: lights up the gentlest way from there to a hub with a ticket office.
easiest_way_down = shown

; Parts of trails and lifts behind a mountain, names there, and terrain parks
; mostly behind one: default (lines are faint, names stay), hidden (short parts of
; lines stay faint; trails on slopes that face away from you fade).
covered_lines = hidden

; How the landscape looks while the map is open: default (as in the game), bright
; (whiter snow, paler shadows), painted (like a printed piste map, and always
; under a clear daytime sky, with a painted sky and distant haze; the real
; time and weather do not change).
map_look = painted

; Label colours as sRGB hexadecimal values (#RRGGBB).
light_color = #FFFFFF
dark_color = #26262B
)INI";

// Writes it. A file that is there already stays as it is.
void create_missing_ini(const std::filesystem::path& path) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    constexpr DWORD size = static_cast<DWORD>(sizeof(kDefaultSettingsIni) - 1);
    DWORD written = 0;
    const bool complete = WriteFile(file, kDefaultSettingsIni, size, &written, nullptr) && written == size;
    CloseHandle(file);
    if (!complete) DeleteFileW(path.c_str()); // rather none than a part of it
}

// Reads the INI by the same rules as the Lua script: ';' starts a comment anywhere on a
// line, '#' only at its start, as colours have one. Entries count before any section and in
// [ResortMap], and the last one of several.
using IniEntries = std::unordered_map<std::string, std::string>;

bool read_ini_entries(const std::filesystem::path& path, IniEntries& entries) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    std::string line;
    std::size_t total = 0;
    bool inSection = true;
    while (std::getline(input, line)) {
        total += line.size() + 1;
        if (line.size() > 8192 || total > 262144) return false;
        const auto comment = line.find(';');
        if (comment != std::string::npos) line.resize(comment);
        line = lower_trim(line);
        if (line.empty() || line.front() == '#') continue;
        if (line.front() == '[') {
            if (line.size() >= 2 && line.back() == ']')
                inSection = lower_trim(line.substr(1, line.size() - 2)) == "resortmap";
            continue;
        }
        if (!inSection) continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const auto key = lower_trim(line.substr(0, eq));
        if (key.empty() || !std::all_of(key.begin(), key.end(), [](char c) {
                return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }))
            continue;
        entries[key] = lower_trim(line.substr(eq + 1));
    }
    return !input.bad();
}

const std::string* ini_value(const IniEntries& entries, const char* key) {
    const auto found = entries.find(key);
    return found == entries.end() ? nullptr : &found->second;
}

std::optional<bool> parse_flag(const std::string& value) {
    if (value == "true" || value == "1" || value == "yes") return true;
    if (value == "false" || value == "0" || value == "no") return false;
    return std::nullopt;
}

// The option that a value stands for: its place in the list of their names.
template <typename Option = int>
std::optional<Option> parse_name(std::span<const char* const> names, const std::string& value) {
    for (std::size_t i = 0; i < names.size(); ++i)
        if (names[i] && value == names[i]) return static_cast<Option>(i);
    return std::nullopt;
}

// In the order of the options they stand for.
constexpr const char* kLineStyleNames[] = {"solid", "dashed", "hidden", "soft shaded", "hatched"};
constexpr const char* kTextStyleNames[] = {"default", "inverted", "box"};

std::optional<double> parse_length(const std::string& value, double low, double high) {
    double number = 0.0;
    const char* end = value.data() + value.size();
    if (std::from_chars(value.data(), end, number).ptr != end || !(number >= low && number <= high)) return std::nullopt;
    return number;
}

// The other options. Each has a list of values for the INI. `target` is the place of the
// chosen one in it, and `standard` of the one that counts without an entry in the INI.
enum : int { kMarkersDefault, kMarkersArrows, kMarkersNone };
int g_nameColour = 1;       // 1 = match trail
int g_liftNamePosition = 1; // 1 = along lift
int g_trailMarkers = kMarkersArrows;
int g_ungroomedStyle = 0;   // 1 = dotted
int g_nightStyle = 1;       // 1 = glow
int g_liftTimes = 1;        // 1 = shown
int g_hubFacilities = 1;    // 1 = shown
int g_mapLook = 2;          // 1 = bright, 2 = painted
int g_easiestWay = 1;       // 1 = shown for the hub under the mouse
int g_coveredLines = 1;     // 1 = hidden
int g_areaColour = 0;       // index into kAreaColours, or one past it: match difficulty
struct ChoiceSetting {
    const char* key;
    std::array<const char*, 7> values; // unused entries are null
    int standard;
    int* target;
};
const ChoiceSetting kChoiceSettings[] = {
    {"trail_name_position", {"default", "along trail", "curved"}, kNamesCurved, &g_trailNamePosition},
    {"trail_name_colour", {"default", "match trail"}, 1, &g_nameColour},
    {"lift_name_position", {"default", "along lift"}, 1, &g_liftNamePosition},
    {"trail_markers", {"default", "arrows", "none"}, kMarkersArrows, &g_trailMarkers},
    {"ungroomed_trails", {"default", "dotted"}, 0, &g_ungroomedStyle},
    {"night_skiing", {"default", "glow"}, 1, &g_nightStyle},
    {"last_lift_times", {"default", "shown"}, 1, &g_liftTimes},
    {"hub_facilities", {"default", "shown"}, 1, &g_hubFacilities},
    {"easiest_way_down", {"default", "shown"}, 1, &g_easiestWay},
    {"covered_lines", {"default", "hidden"}, 1, &g_coveredLines},
    {"map_look", {"default", "bright", "painted"}, 2, &g_mapLook},
    {"bowl_area_colour", {"lemon", "sand", "violet", "pink", "teal", "white",
                          "match difficulty"}, 0, &g_areaColour},
};
constexpr std::size_t kChoiceCount = std::size(kChoiceSettings);

// The presets. Painted Map has the standard value of every option. Default leaves the map as
// the game makes it, also where this mod has no option for it. Custom uses the options in
// the INI, which the other two leave out of account.
enum : int { kPresetPainted, kPresetDefault, kPresetCustom };
constexpr const char* kPresetNames[] = {"painted map", "default", "custom"};
int g_preset = kPresetPainted;
bool map_left_alone() { return g_preset == kPresetDefault; }
bool hides_covered() { return g_coveredLines == 1; }

// The limit that the distance slider sets: what is on the map fades out over `width`, from
// `start` on. Distances are level ones in the direction of the view, so that the limit does
// not depend on where the camera is.
struct FarLimit {
    bool on = false;
    double dx = 0.0, dy = 0.0, start = 0.0, width = 1.0;
    std::uint64_t version = 0;
    double shown(double x, double y) const { // 1 before the limit, 0 past it
        if (!on) return 1.0;
        const double t = std::clamp((x * dx + y * dy - start) / width, 0.0, 1.0);
        return 1.0 - t * t * (3.0 - 2.0 * t);
    }
} g_farLimit;

// The options that can change while the game runs, as this mod uses them.
struct VisualSettings {
    int preset = kPresetPainted;
    StrokeStyle stroke = StrokeStyle::Hatched;
    TextStyle text = TextStyle::Default;
    double dash = 7.0, gap = 15.0;
    std::array<int, kChoiceCount> choices{};
    VisualSettings() {
        for (std::size_t i = 0; i < kChoiceCount; ++i) choices[i] = kChoiceSettings[i].standard;
    }
    bool operator==(const VisualSettings&) const = default;
};

// Replaces the options with those of the preset. An INI without a preset counts as custom if
// any of its options differs from the standard value.
void apply_preset(VisualSettings& settings, std::optional<int> preset) {
    if (!preset) {
        VisualSettings rounded = settings; // the settings menu only has whole numbers
        rounded.dash = std::round(rounded.dash);
        rounded.gap = std::round(rounded.gap);
        preset = rounded == VisualSettings{} ? kPresetPainted : kPresetCustom;
    }
    if (*preset != kPresetCustom) settings = {};
    settings.preset = *preset;
    if (*preset != kPresetDefault) return;
    settings.stroke = StrokeStyle::Solid; // nothing that shades or hides bowls
    settings.choices.fill(0);             // "default" in every list that has it
}

// Starts using the settings. False if they are what was used already.
bool use_visual_settings(const VisualSettings& settings) {
    bool changed = false;
    const auto use = [&](auto& current, const auto& value) {
        changed |= current != value;
        current = value;
    };
    use(g_preset, settings.preset);
    use(g_strokeStyle, settings.stroke);
    use(g_textStyle, settings.text);
    use(g_dashLength, settings.dash);
    use(g_gapLength, settings.gap);
    for (std::size_t i = 0; i < kChoiceCount; ++i) use(*kChoiceSettings[i].target, settings.choices[i]);
    return changed;
}

std::string describe(const VisualSettings& settings) {
    std::string text = std::string("preset=") + kPresetNames[settings.preset] +
        ", lines=" + kLineStyleNames[static_cast<int>(settings.stroke)] +
        ", trail_name_text=" + kTextStyleNames[static_cast<int>(settings.text)] +
        ", dash=" + std::to_string(settings.dash) + ", gap=" + std::to_string(settings.gap);
    for (std::size_t i = 0; i < kChoiceCount; ++i)
        text += std::string(", ") + kChoiceSettings[i].key + "=" +
                kChoiceSettings[i].values[static_cast<std::size_t>(settings.choices[i])];
    return text;
}

// Colours of soft shaded and hatched bowls, as linear values.
constexpr std::array<std::array<float, 4>, 6> kAreaColours{{
    {1.f, 0.815f, 0.045f, 1.f},    // lemon #FFE93C
    {0.723f, 0.429f, 0.133f, 1.f}, // sand #DCAF66
    {0.301f, 0.082f, 0.723f, 1.f}, // violet #9552DC
    {0.871f, 0.054f, 0.371f, 1.f}, // pink #F042A4
    {0.005f, 0.456f, 0.376f, 1.f}, // teal #10B4A5
    {1.f, 1.f, 1.f, 1.f},          // white
}};

bool g_groundShading = false; // shaded styles lie on the terrain: see "Ground shading"

bool shades_bowls(StrokeStyle style) {
    return style == StrokeStyle::SoftShaded || style == StrokeStyle::Hatched;
}

// These styles leave out a bowl's line; the shaded ones fill its area instead.
bool hides_bowl_lines(StrokeStyle style) {
    return style == StrokeStyle::Hidden || shades_bowls(style);
}

void warn_about_value(const char* key, const std::string& value, const char* expected) {
    write_status(std::string("WARNING: Invalid ") + key + " value: " + value + " (expected " + expected + ")");
}

// The visual options of an INI. An invalid value is reported and the standard one used.
// `complete`: every value is valid, and none of the main options is missing.
VisualSettings parse_visual_settings(const IniEntries& entries, bool& complete) {
    VisualSettings settings;
    complete = true;
    const auto option = [&](const char* key, bool main, auto& target, const char* expected, const auto& parse) {
        const auto* value = ini_value(entries, key);
        if (!value) {
            complete = complete && !main;
        } else if (const auto parsed = parse(*value)) {
            target = *parsed;
        } else {
            complete = false;
            warn_about_value(key, *value, expected);
        }
    };
    option("lines", true, settings.stroke, "dashed, solid, hidden, soft shaded or hatched",
           [](const std::string& value) { return parse_name<StrokeStyle>(kLineStyleNames, value); });
    option("trail_name_text", true, settings.text, "default, inverted or box", [](const std::string& value) {
        return parse_name<TextStyle>(kTextStyleNames, value == "yellow" ? "default" : value); // another name for it
    });
    option("dash_length", true, settings.dash, "a number from 3 to 30",
           [](const std::string& value) { return parse_length(value, 3.0, 30.0); });
    option("gap_length", true, settings.gap, "a number from 4 to 60",
           [](const std::string& value) { return parse_length(value, 4.0, 60.0); });
    for (std::size_t i = 0; i < kChoiceCount; ++i)
        option(kChoiceSettings[i].key, false, settings.choices[i], "a listed value; see the README",
               [i](const std::string& value) { return parse_name(kChoiceSettings[i].values, value); });
    std::optional<int> preset;
    option("preset", false, preset, "painted map, default or custom",
           [](const std::string& value) { return parse_name(kPresetNames, value); });
    apply_preset(settings, preset);
    return settings;
}

std::filesystem::path ini_path() { return g_modDirectory / L"ResortMapViewTweaks.ini"; }

// Tells whether the INI has changed.
struct IniStamp {
    std::uint32_t written[2]{}, bytes = 0; // the time, low and high part
    bool operator==(const IniStamp&) const = default;
};
std::optional<IniStamp> g_iniStamp; // of the file that is in use

std::optional<IniStamp> current_ini_stamp() {
    WIN32_FILE_ATTRIBUTE_DATA file{};
    if (g_modDirectory.empty() || !GetFileAttributesExW(ini_path().c_str(), GetFileExInfoStandard, &file) ||
        file.nFileSizeHigh || !file.nFileSizeLow || file.nFileSizeLow > 262144) return std::nullopt;
    return IniStamp{{file.ftLastWriteTime.dwLowDateTime, file.ftLastWriteTime.dwHighDateTime}, file.nFileSizeLow};
}

// All settings, when the game starts. Without an INI the standard ones are used.
void load_mod_settings() {
    g_modDirectory = resolve_mod_folder();
    if (g_modDirectory.empty()) return;
    // An INI that is named after the mod's folder is taken over if there is no other one.
    std::error_code error;
    std::filesystem::copy_file(g_modDirectory / L"ResortMapBowlTweaks.ini", ini_path(),
                               std::filesystem::copy_options::skip_existing, error);
    create_missing_ini(ini_path());
    IniEntries entries;
    if (!read_ini_entries(ini_path(), entries)) return;
    // First of all, as without it nothing is written, not even the folder for the log.
    if (const auto* debug = ini_value(entries, "debug")) g_debugEnabled = parse_flag(*debug).value_or(false);
    if (g_debugEnabled)
        if (const auto log = output_path(L"ResortMapViewTweaks.log"); !log.empty())
            std::ofstream(log, std::ios::trunc) << "ResortMapViewTweaks 1.9.1\n";
    if (const auto* value = ini_value(entries, "id_label_style")) {
        if (const auto flag = parse_flag(*value)) g_labelsByIndex = *flag;
        else warn_about_value("id_label_style", *value, "true or false");
    }
    bool complete = false;
    const auto visual = parse_visual_settings(entries, complete);
    use_visual_settings(visual);
    std::string colours;
    for (const auto& [key, colour] : {std::pair{"light_color", &g_lightColor}, {"light_colour", &g_lightColor},
                                      {"dark_color", &g_darkColor}, {"dark_colour", &g_darkColor}}) {
        const auto* value = ini_value(entries, key);
        if (!value) continue;
        if (parse_colour(*value, *colour)) colours += std::string(", ") + key + "=" + *value;
        else warn_about_value(key, *value, "#RRGGBB");
    }
    g_iniStamp = current_ini_stamp();
    write_status("INI file: " + ini_path().string());
    write_status("Settings: " + describe(visual) + colours + ", id_label_style=" + (g_labelsByIndex ? "true" : "false"));
}

// The visual options can change while the game runs: they are read again when the map is
// built, and while it is open, if the INI has changed. A file that is only half written, or
// that has an invalid value, changes nothing and is looked at again the next time.
// `pause`: seconds since the last check for which it is not checked again.
void reload_visual_settings_if_changed(double pause = 0.0) {
    static std::chrono::steady_clock::time_point checked{};
    const auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<double>(now - checked).count() < pause) return;
    checked = now;
    const auto stamp = current_ini_stamp();
    IniEntries entries;
    if (!stamp || stamp == g_iniStamp || !read_ini_entries(ini_path(), entries)) return;
    bool complete = false;
    const auto settings = parse_visual_settings(entries, complete);
    if (!complete) return write_status("CONFIG_RELOAD: the INI is not complete; the settings stay as they are.");
    if (current_ini_stamp() != stamp) return; // it changed while it was read
    g_iniStamp = stamp;
    if (use_visual_settings(settings)) write_status("CONFIG_RELOAD: " + describe(settings));
}

// The map widget's stroke layer has a list of records, one for each line.
constexpr std::uintptr_t kLayerStrokesOffset = 0x328, kStrokeBytes = 72;

bool read_stroke_list(std::uintptr_t layer, ArrayHeader& strokes) {
    return layer && read_at(layer + kLayerStrokesOffset, strokes) && strokes.data &&
           strokes.num >= 1 && strokes.num <= 16384 && strokes.max >= strokes.num;
}

// The painter of lines gets a pointer to the colour in one of those records. Other widgets
// use it as well: this makes sure that the record is one of the map's, and finds the index
// of its trail or lift.
bool try_painted_map_record(std::uintptr_t colorPtr, std::int32_t& index) {
    ArrayHeader strokes{};
    if (!colorPtr || !read_stroke_list(g_mapStrokeLayer, strokes) ||
        colorPtr < strokes.data + 0x20) return false;
    const std::uintptr_t offset = colorPtr - strokes.data - 0x20;
    if (offset % kStrokeBytes != 0 || offset / kStrokeBytes >= static_cast<std::size_t>(strokes.num))
        return false;
    return read_at(colorPtr + 24, index); // record +0x38
}

// The game draws closed trails dashed (record +0x3C): it splits the line itself and
// calls the painter once per dash.
bool painted_record_is_closed(std::uintptr_t colorPtr) {
    std::uint8_t dashed = 0;
    return read_at(colorPtr + 28, dashed) && dashed == 1; // record +0x3C
}

// Space left in a trail's line for its name: rectangles centred on (cx, cy) and
// aligned to the unit vector (ux, uy), in the same 2-D map coordinates as the
// strokes. A straight name has one, a curved name a chain of them.
struct NameGap { double cx, cy, ux, uy, halfLength, halfHeight; };
struct NameGaps {
    std::vector<NameGap> parts;
    LabelBox area{};       // around all of them
    std::uint64_t id = 0;  // of this placement of the name
};
std::unordered_map<std::int32_t, NameGaps> g_nameGaps; // by source-record index
bool g_nameGapsShown = false; // false while the game hides the label canvas

bool inside_gap(const NameGap& gap, double x, double y, double margin) {
    const double dx = x - gap.cx, dy = y - gap.cy;
    return std::abs(dx * gap.ux + dy * gap.uy) <= gap.halfLength + margin &&
           std::abs(dy * gap.ux - dx * gap.uy) <= gap.halfHeight + margin;
}

LabelBox box_around(const NameGap& gap) {
    const double x = gap.halfLength * std::abs(gap.ux) + gap.halfHeight * std::abs(gap.uy);
    const double y = gap.halfLength * std::abs(gap.uy) + gap.halfHeight * std::abs(gap.ux);
    return {gap.cx - x, gap.cy - y, gap.cx + x, gap.cy + y};
}

NameGaps name_gaps(std::vector<NameGap> parts) {
    static std::uint64_t lastId = 0;
    NameGaps gaps{std::move(parts), kNoBox, ++lastId};
    for (const auto& part : gaps.parts) gaps.area = joined(gaps.area, box_around(part));
    return gaps;
}

// Call visit(piece) with each part of a line outside the space for a name.
template<class Visit>
void visit_outside(PathView path, const NameGaps& gaps, const Visit& visit) {
    struct Inside { double enter, leave; }; // a part of a segment inside a gap, from 0 to 1
    std::vector<Inside> inside;
    std::vector<Vector2D> piece;
    const auto end_piece = [&] {
        if (piece.size() >= 2) visit(PathView(piece));
        piece.clear();
    };
    for (std::size_t i = 1; i < path.size(); ++i) {
        const Vector2D a = path[i - 1], b = path[i];
        inside.clear();
        if (std::max(a.x, b.x) >= gaps.area.left && std::min(a.x, b.x) <= gaps.area.right &&
            std::max(a.y, b.y) >= gaps.area.top && std::min(a.y, b.y) <= gaps.area.bottom) {
            for (const auto& gap : gaps.parts) {
                const double dx = a.x - gap.cx, dy = a.y - gap.cy;
                const double start[2] = {dx * gap.ux + dy * gap.uy, dy * gap.ux - dx * gap.uy};
                const double delta[2] = {(b.x - a.x) * gap.ux + (b.y - a.y) * gap.uy,
                                         (b.y - a.y) * gap.ux - (b.x - a.x) * gap.uy};
                const double half[2] = {gap.halfLength, gap.halfHeight};
                double enter = 0.0, leave = 1.0;
                for (int axis = 0; axis < 2; ++axis) {
                    if (std::abs(delta[axis]) < 1e-9) {
                        if (std::abs(start[axis]) >= half[axis]) leave = -1.0;
                        continue;
                    }
                    double t0 = (-half[axis] - start[axis]) / delta[axis];
                    double t1 = (half[axis] - start[axis]) / delta[axis];
                    if (t0 > t1) std::swap(t0, t1);
                    enter = std::max(enter, t0);
                    leave = std::min(leave, t1);
                }
                if (enter < leave) inside.push_back({enter, leave});
            }
            std::sort(inside.begin(), inside.end(),
                      [](const Inside& x, const Inside& y) { return x.enter < y.enter; });
        }
        const auto at = [&](double t) -> Vector2D {
            return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
        };
        double from = 0.0; // the start of what is left of this segment
        for (const auto& [enter, leave] : inside) {
            if (enter > from) {
                if (piece.empty()) piece.push_back(at(from));
                piece.push_back(at(enter));
            }
            end_piece();
            from = std::max(from, leave);
        }
        if (from < 1.0) {
            if (piece.empty()) piece.push_back(at(from));
            piece.push_back(b);
        }
    }
    end_piece();
}

// A line cut up for painting. Each part is a run of points and how to draw it.
struct LineParts {
    enum class Kind { Line, Glow, Dots, Arrow };
    struct Part { Kind kind; std::size_t first, count; };
    std::vector<Vector2D> points;
    std::vector<Part> parts;

    void clear() { points.clear(); parts.clear(); }
    // Makes a part of all points from `first` on. One point alone is no line.
    void end_part(Kind kind, std::size_t first) {
        if (points.size() < first + (kind == Kind::Dots ? 1 : 2)) points.resize(first);
        else parts.push_back({kind, first, points.size() - first});
    }
    PathView view(const Part& part) const { return PathView(points).subspan(part.first, part.count); }
};

double path_length(PathView path) {
    double length = 0.0;
    for (std::size_t i = 1; i < path.size(); ++i)
        length += distance(path[i - 1], path[i]);
    return length;
}

// How far along a path each of its points is.
void distances_along(PathView path, std::vector<double>& result) {
    result.assign(path.size(), 0.0);
    for (std::size_t i = 1; i < path.size(); ++i)
        result[i] = result[i - 1] + distance(path[i - 1], path[i]);
}

void add_line(PathView path, LineParts& result) {
    const std::size_t first = result.points.size();
    result.points.insert(result.points.end(), path.begin(), path.end());
    result.end_part(LineParts::Kind::Line, first);
}

// Splits a line into dashes. Its points are places on the map as the camera sees it, so
// dashes and gaps are equally long everywhere and from every side.
void add_dashes(PathView path, double configuredDash, double configuredGap, LineParts& result) {
    const double length = path_length(path);
    if (!std::isfinite(length) || length < 1.0) return add_line(path, result);
    // Longer ones on a line that would have too many, on a large map seen from close by.
    const double scale = std::max(1.0, length /
        (kMaximumDashesPerStroke * (configuredDash + configuredGap)));
    const double dash = configuredDash * scale;
    const double period = (configuredDash + configuredGap) * scale;
    const std::size_t before = result.parts.size();
    std::size_t first = result.points.size(); // of the current dash
    const auto end_dash = [&] {
        result.end_part(LineParts::Kind::Line, first);
        first = result.points.size();
    };
    double phase = 0.0;
    for (std::size_t i = 1; i < path.size(); ++i) {
        const Vector2D a = path[i - 1], b = path[i];
        const double len = distance(a, b);
        if (len < 1e-8) continue;
        double pos = 0.0;
        while (pos < len - 1e-8) {
            const bool ink = phase < dash - 1e-8;
            const double boundary = ink ? dash : period;
            const double step = std::min(len - pos, boundary - phase);
            if (step <= 1e-8) {
                phase = ink ? dash : 0.0;
                if (ink) end_dash();
                continue;
            }
            if (ink) {
                const auto lerp = [&](double along) -> Vector2D {
                    const double t = along / len;
                    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
                };
                if (result.points.size() == first) result.points.push_back(lerp(pos));
                result.points.push_back(lerp(pos + step));
            }
            pos += step;
            phase += step;
            if (ink && phase >= dash - 1e-8 && phase < period - 1e-8) end_dash();
            if (phase >= period - 1e-8) phase = 0.0;
        }
    }
    end_dash();
    if (result.parts.size() == before) add_line(path, result);
}

// A set of trails, by source-record index.
struct TrailSet {
    std::bitset<kMaxSourceRecords> bits;
    void insert(std::int32_t index) {
        if (index >= 0 && index < kMaxSourceRecords) bits.set(static_cast<std::size_t>(index));
    }
    bool contains(std::int32_t index) const {
        return index >= 0 && index < kMaxSourceRecords && bits.test(static_cast<std::size_t>(index));
    }
    bool operator==(const TrailSet&) const = default;
};

// The trails the game highlights while the mouse is on a legend row or a name,
// or nothing if all trails are shown normally.
bool g_highlightReadable = false;
std::optional<TrailSet> highlighted_trails(std::uintptr_t layer) {
    struct Entry { std::int32_t index, rest[2]; }; // of the game's set
    std::array<Entry, kMaxSourceRecords> list;
    std::uint8_t active = 0;
    ArrayHeader entries{};
    if (!g_highlightReadable || !read_at(layer + 0x3A8, active) || active != 1 ||
        !read_at(layer + 0x358, entries) || !entries.data || entries.num <= 0 ||
        entries.num > kMaxSourceRecords ||
        !safe_copy(list.data(), reinterpret_cast<const void*>(entries.data),
                   static_cast<std::size_t>(entries.num) * sizeof(Entry))) return std::nullopt;
    TrailSet trails;
    for (std::int32_t i = 0; i < entries.num; ++i) trails.insert(list[static_cast<std::size_t>(i)].index);
    return trails;
}

// What is known about each trail, bowl and lift; worked out when the map is built.
struct TrailFacts {
    bool trail = false;     // a trail or bowl, not a lift
    bool uphill = false;    // the line is stored bottom to top
    bool known = false;     // matched to the game's trail register
    bool groomed = false;
    bool night = false;
    std::int32_t id = -1;   // in the trail register
    std::uint8_t difficulty = 0xFF;
    double length = 0.0;    // centimetres; down the middle for a bowl
};
std::vector<TrailFacts> g_trailFacts; // by source-record index

const TrailFacts* trail_facts(std::int32_t index) {
    if (index < 0 || static_cast<std::size_t>(index) >= g_trailFacts.size()) return nullptr;
    return &g_trailFacts[static_cast<std::size_t>(index)];
}

// The game draws the difficulty symbols along a trail with this function. Its
// context holds pointers to the geometry, the shape, the element list and a brush.
using PaintSymbolFn = void(__fastcall*)(std::uintptr_t context, const Vector2D* position,
                                        float diameter, const float* color, std::int32_t layer);
PaintSymbolFn g_originalPaintSymbol = nullptr;

// Call visit(point, unit direction) at `first` and then every `step` along a path.
template<class Visit>
void walk_path(PathView path, double first, double step, const Visit& visit) {
    double next = first, along = 0.0;
    for (std::size_t i = 1; i < path.size(); ++i) {
        const Vector2D a = path[i - 1], b = path[i];
        const double length = distance(a, b);
        if (length < 1e-8) continue;
        const Vector2D direction{(b.x - a.x) / length, (b.y - a.y) / length};
        for (; next <= along + length; next += step) {
            const double t = next - along;
            visit(Vector2D{a.x + direction.x * t, a.y + direction.y * t}, direction);
        }
        along += length;
    }
}

// Double chevrons pointing down the trail, as on printed piste maps.
void add_arrows(PathView path, bool uphill, float thickness, LineParts& result) {
    constexpr double kSpacing = 170.0, kShortest = 70.0;
    const double length = path_length(path);
    if (!std::isfinite(length) || length < kShortest) return;
    const int count = std::clamp(static_cast<int>(length / kSpacing), 1, 64);
    const double step = length / count;
    const double size = std::max(6.0, thickness * 1.5);
    walk_path(path, step / 2, step, [&](const Vector2D& p, Vector2D d) {
        if (uphill) d = {-d.x, -d.y};
        for (const double offset : {0.05 * size, 1.05 * size}) {
            const Vector2D tip{p.x + d.x * offset, p.y + d.y * offset};
            const Vector2D back{tip.x - d.x * size, tip.y - d.y * size};
            const std::size_t first = result.points.size();
            result.points.push_back({back.x - d.y * size, back.y + d.x * size});
            result.points.push_back(tip);
            result.points.push_back({back.x + d.y * size, back.y - d.x * size});
            result.end_part(LineParts::Kind::Arrow, first);
        }
    });
}

float dot_diameter(float thickness) { return std::max(4.0f, thickness * 1.15f); }

// The middles of round dots along a line.
void add_dots(PathView path, float thickness, LineParts& result) {
    constexpr double kMaximumDots = 240.0;
    const double length = path_length(path);
    if (!std::isfinite(length) || length < 1.0) return;
    const double step = std::max(dot_diameter(thickness) * 2.1, length / kMaximumDots);
    const std::size_t first = result.points.size();
    walk_path(path, step / 2, step,
              [&](const Vector2D& p, const Vector2D&) { result.points.push_back(p); });
    result.end_part(LineParts::Kind::Dots, first);
}

// Round dots with a light rim, drawn with the game's own marker painter.
void paint_dots(std::uintptr_t elementList, std::uintptr_t layerId, std::uintptr_t geometry,
                PathView middles, const float* color, float thickness, float opacity) {
    const float diameter = dot_diameter(thickness);
    const std::uint8_t circle = 1; // circles do not use the brush
    const std::uintptr_t context[4] = {geometry, reinterpret_cast<std::uintptr_t>(&circle),
                                       elementList, 0};
    const auto painter = reinterpret_cast<std::uintptr_t>(&context[0]);
    const float rim[4] = {g_lightColor[0], g_lightColor[1], g_lightColor[2], opacity * 0.8f};
    const float fill[4] = {color[0], color[1], color[2], color[3] * opacity};
    const auto layer = static_cast<std::int32_t>(layerId);
    for (const auto& p : middles) {
        g_originalPaintSymbol(painter, &p, diameter + 3.0f, rim, layer);
        g_originalPaintSymbol(painter, &p, diameter, fill, layer + 1);
    }
}

constexpr float kLampColour[4] = {1.0f, 0.72f, 0.18f, 1.0f}; // night skiing glow

// How to paint a part of a line that is partly behind terrain (see ShownLines).
struct PartLook { float strength = 1.f; bool edge = false; };
class ShownLines;
const ShownLines* g_shownLines = nullptr; // while a map layer is painted
PartLook part_look(std::uintptr_t colorPtr);

// What this mod changes about a line of the map.
struct LineLook {
    bool dashed = false, dotted = false, glow = false;
    bool arrows = false, uphill = false;
    float thickness = 0.f;
    double dash = 0.0, gap = 0.0;
    bool operator==(const LineLook&) const = default;
};

// The lines of the map as they were last cut up, in the order in which the game paints
// them. A line that is still the same is painted from here again.
struct CutLine {
    std::vector<Vector2D> path; // what it was cut from
    LineLook look;
    std::uint64_t gaps = 0;     // the space for its name; 0 without
    LineParts parts;
};
std::vector<CutLine> g_cutLines;
std::size_t g_nextCutLine = 0; // back at the start each time the map layer is painted

// The next line, cut up as wanted. Null if the painter's points cannot be used.
const LineParts* cut_next_line(std::uintptr_t pointArray, const LineLook& look, const NameGaps* gaps) {
    constexpr std::size_t kMostLines = 4096;
    ArrayHeader points{};
    if (!read_at(pointArray, points) || points.num < 2 || points.num > 4096 ||
        points.max < points.num || !points.data) return nullptr;
    if (g_nextCutLine >= kMostLines) g_nextCutLine = 0;
    if (g_nextCutLine == g_cutLines.size()) g_cutLines.emplace_back();
    auto& line = g_cutLines[g_nextCutLine];
    const auto count = static_cast<std::size_t>(points.num);
    const std::size_t bytes = count * sizeof(Vector2D);
    const std::uint64_t gapsId = gaps ? gaps->id : 0;
    if (line.path.size() == count && line.look == look && line.gaps == gapsId &&
        same_bytes(line.path.data(), points.data, bytes)) {
        ++g_nextCutLine;
        return &line.parts;
    }
    line.path.resize(count);
    if (!safe_copy(line.path.data(), reinterpret_cast<const void*>(points.data), bytes) ||
        !std::all_of(line.path.begin(), line.path.end(), [](const Vector2D& p) {
            return std::isfinite(p.x) && std::isfinite(p.y) &&
                   std::abs(p.x) <= 1e9 && std::abs(p.y) <= 1e9; })) {
        line.path.clear();
        return nullptr;
    }
    line.look = look;
    line.gaps = gapsId;
    line.parts.clear();
    const auto add_piece = [&](PathView piece) {
        auto& parts = line.parts;
        if (look.glow) {
            add_line(piece, parts);
            parts.parts.back().kind = LineParts::Kind::Glow;
        }
        if (look.dotted) add_dots(piece, look.thickness, parts);
        else if (look.dashed) add_dashes(piece, look.dash, look.gap, parts);
        else add_line(piece, parts);
        if (look.arrows) add_arrows(piece, look.uphill, look.thickness, parts);
    };
    if (gaps) visit_outside(line.path, *gaps, add_piece);
    else add_piece(line.path);
    ++g_nextCutLine;
    return &line.parts;
}

// The game's painter of lines. A line of the map is cut up as the options want it, and that
// painter then draws every part of it.
void __fastcall hooked_paint_line(std::uintptr_t elementList,
                                  std::uintptr_t layerId,
                                  std::uintptr_t geometry,
                                  std::uintptr_t pointArray,
                                  std::uintptr_t colorPtr,
                                  float thickness, float opacity,
                                  unsigned char highlight) {
    if (!g_originalPaintLine) return;
    const PartLook shown = part_look(colorPtr);
    opacity *= shown.strength;
    const auto original = [&]() {
        g_originalPaintLine(elementList, layerId, geometry, pointArray,
                            colorPtr, thickness, opacity, highlight);
    };
    std::int32_t sourceIndex = -1;
    if (!try_painted_map_record(colorPtr, sourceIndex)) return original();
    const StrokeStyle style = g_strokeStyle;
    const bool bowl = index_is_replaced_bowl(sourceIndex);
    // The points of hidden bowl lines are blanked as well before they get here.
    if (bowl && hides_bowl_lines(style)) return;
    const NameGaps* gaps = nullptr;
    if (g_nameGapsShown)
        if (const auto found = g_nameGaps.find(sourceIndex); found != g_nameGaps.end())
            gaps = &found->second;
    // Closed trails come here as the game's own dashes, which stay as they are. Lines
    // of 12 and over are lifts and the bars across line ends.
    const bool plain = !painted_record_is_closed(colorPtr) && thickness < 12.0f;
    const auto* facts = plain ? trail_facts(sourceIndex) : nullptr;
    if (facts && !facts->trail) facts = nullptr;
    LineLook look;
    look.dashed = plain && bowl && style == StrokeStyle::Dashed;
    look.dotted = facts && !bowl && facts->known && !facts->groomed &&
                  g_ungroomedStyle == 1 && g_originalPaintSymbol;
    look.glow = facts && facts->night && g_nightStyle == 1;
    look.arrows = facts && !shown.edge && g_trailMarkers == kMarkersArrows;
    std::array<float, 4> color{};
    if ((!gaps && !look.dashed && !look.dotted && !look.glow && !look.arrows) ||
        !read_at(colorPtr, color)) return original();
    look.uphill = look.arrows && facts->uphill;
    look.thickness = thickness;
    if (look.dashed) {
        look.dash = g_dashLength;
        look.gap = g_gapLength;
    }
    const auto* line = cut_next_line(pointArray, look, gaps);
    if (!line) return original();
    const auto paint = [&](PathView part, std::uintptr_t layer, const float* lineColor,
                           float width, float alpha) {
        const auto size = static_cast<std::int32_t>(part.size());
        const ArrayHeader view{reinterpret_cast<std::uintptr_t>(part.data()), size, size};
        g_originalPaintLine(elementList, layer, geometry,
            reinterpret_cast<std::uintptr_t>(&view),
            reinterpret_cast<std::uintptr_t>(lineColor), width, alpha, highlight);
    };
    for (const auto& part : line->parts) {
        const PathView points = line->view(part);
        switch (part.kind) {
        case LineParts::Kind::Line:
            paint(points, layerId, color.data(), thickness, opacity);
            break;
        case LineParts::Kind::Glow: // two soft bands under the line, like lamplight on the snow
            paint(points, layerId - 1, kLampColour, thickness + 14.0f, opacity * 0.25f);
            paint(points, layerId - 1, kLampColour, thickness + 8.0f, opacity * 0.45f);
            break;
        case LineParts::Kind::Dots:
            paint_dots(elementList, layerId, geometry, points, color.data(), thickness, opacity);
            break;
        case LineParts::Kind::Arrow:
            paint(points, layerId + 2, color.data(), std::max(2.0f, thickness * 0.5f), opacity);
            break;
        }
    }
}

// The difficulty symbols along a trail are drawn separately from its line.
// Leave them out if arrows or plain lines were chosen, and where they would
// sit under a trail name.
void __fastcall hooked_paint_symbol(std::uintptr_t context, const Vector2D* position,
                                    float diameter, const float* color, std::int32_t layer) {
    if (g_trailMarkers != kMarkersDefault) return;
    if (g_nameGapsShown && position) {
        // A fixed margin, so a symbol's outer and inner discs go together. The
        // corners of a turned rectangle with a margin reach a little further.
        constexpr double kMargin = 6.0, kReach = kMargin * 1.5;
        const Vector2D p = *position;
        for (const auto& [index, gaps] : g_nameGaps) {
            if (p.x < gaps.area.left - kReach || p.x > gaps.area.right + kReach ||
                p.y < gaps.area.top - kReach || p.y > gaps.area.bottom + kReach) continue;
            for (const auto& part : gaps.parts)
                if (inside_gap(part, p.x, p.y, kMargin)) return;
        }
    }
    g_originalPaintSymbol(context, position, diameter, color, layer);
}

// --- Texts and panels ----------------------------------------------------------------
struct SlateColorParam { // FSlateColor
    float r, g, b, a;
    std::uint8_t colorUseRule = 0; // 0 = this colour, not one that the widget inherits
    std::uint8_t pad[3]{};
};
static_assert(sizeof(SlateColorParam) == 20);
struct LinearColorParam { float r, g, b, a; };
struct MarginParam { float left, top, right, bottom; };
static_assert(sizeof(MarginParam) == 16);
struct CanvasAddChildParams {
    RC::Unreal::UObject* content;
    RC::Unreal::UObject* result;
};
static_assert(sizeof(CanvasAddChildParams) == 16);
struct RemoveChildParams {
    RC::Unreal::UObject* content;
    std::uint8_t result;
    std::uint8_t padding[7]{};
};
static_assert(sizeof(RemoveChildParams) == 16);
struct GetPanelChildParams {
    std::int32_t index;
    std::int32_t pad;
    RC::Unreal::UObject* result;
};
static_assert(sizeof(GetPanelChildParams) == 16);

// The text in the game's text object at `address`; empty if it is longer than any name.
std::wstring text_at(std::uintptr_t address) {
    if (!address) return {};
    const auto& value = reinterpret_cast<const RC::Unreal::FText*>(address)->ToFString();
    const auto* chars = *value;
    if (!chars) return {};
    std::size_t length = 0;
    while (length < 256 && chars[length] != L'\0') ++length;
    return length < 256 ? std::wstring(chars, length) : std::wstring{};
}

std::wstring shown_text(RC::Unreal::UObject* text) {
    return text ? text_at(reinterpret_cast<std::uintptr_t>(
                      text->GetValuePtrByPropertyNameInChain<void>(STR("Text")))) : std::wstring{};
}

// A name in lower case and without space around it, to compare it with others.
std::wstring plain_name(std::wstring name) {
    const auto space = [](wchar_t c) { return std::iswspace(static_cast<wint_t>(c)) != 0; };
    while (!name.empty() && space(name.back())) name.pop_back();
    name.erase(name.begin(), std::find_if_not(name.begin(), name.end(), space));
    for (auto& c : name) c = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(c)));
    return name;
}

RC::Unreal::UObject* create_widget(RC::Unreal::UClass* type, RC::Unreal::UObject* outer) {
    if (!type || !outer) return nullptr;
    RC::Unreal::FStaticConstructObjectParameters params{type, outer};
    return RC::Unreal::UObjectGlobals::StaticConstructObject(params);
}

std::int32_t child_count(RC::Unreal::UObject* panel) {
    std::int32_t count = 0;
    if (panel && panel->IsA(g_panelWidgetClass)) panel->ProcessEvent(g_getChildrenCountFn, &count);
    return count;
}

RC::Unreal::UObject* child_at(RC::Unreal::UObject* panel, std::int32_t index) {
    if (index < 0 || index >= child_count(panel)) return nullptr;
    GetPanelChildParams child{index, 0, nullptr};
    panel->ProcessEvent(g_getChildAtFn, &child);
    return child.result;
}

// The first widgets in a panel; none if it is not a panel.
std::vector<RC::Unreal::UObject*> children_of(RC::Unreal::UObject* panel, std::int32_t most = 16) {
    std::vector<RC::Unreal::UObject*> children;
    const auto count = std::min(child_count(panel), most);
    for (std::int32_t i = 0; i < count; ++i) {
        GetPanelChildParams child{i, 0, nullptr};
        panel->ProcessEvent(g_getChildAtFn, &child);
        if (child.result) children.push_back(child.result);
    }
    return children;
}

// What a widget's place in the panel around it depends on; null if it is in none.
RC::Unreal::UObject* slot_of(RC::Unreal::UObject* widget) {
    RC::Unreal::UObject* slot = nullptr;
    return widget && read_at(reinterpret_cast<std::uintptr_t>(widget) + g_layout.widgetSlot, slot) ? slot : nullptr;
}
RC::Unreal::UObject* canvas_slot_of(RC::Unreal::UObject* widget) {
    auto* slot = slot_of(widget);
    return slot && slot->IsA(g_canvasSlotClass) ? slot : nullptr;
}

// Calls `visit` with every text in a widget.
template <typename Visit>
void for_each_text(RC::Unreal::UObject* widget, const Visit& visit, int depth = 0) {
    if (!widget || depth > 6) return;
    if (widget->IsA(g_textBlockClass)) visit(widget);
    else for (auto* child : children_of(widget)) for_each_text(child, visit, depth + 1);
}

bool contains_text(RC::Unreal::UObject* widget) {
    bool found = false;
    for_each_text(widget, [&](RC::Unreal::UObject*) { found = true; });
    return found;
}

// Copies the font of a text, with its size and outline, to give it back with changes.
bool copy_text_font(RC::Unreal::UObject* text, std::vector<std::byte>& font) {
    if (!text || !g_layout.ready) return false;
    font.assign(g_layout.fontSize, std::byte{0});
    return safe_copy(font.data(), text->GetValuePtrByPropertyNameInChain<void>(STR("Font")), font.size());
}

void set_text_style(RC::Unreal::UObject* text, std::vector<std::byte>& font, const std::array<float, 4>& fill) {
    SlateColorParam colour{fill[0], fill[1], fill[2], fill[3], 0, {}};
    text->ProcessEvent(g_setFontFn, font.data());
    text->ProcessEvent(g_setColorFn, &colour);
}

// Dark letters without an outline, for a plate.
bool apply_plain_dark_text(RC::Unreal::UObject* text) {
    std::vector<std::byte> font;
    if (!copy_text_font(text, font)) return false;
    constexpr std::int32_t none = 0;
    std::memcpy(font.data() + g_layout.fontOutlineSize, &none, sizeof(none));
    set_text_style(text, font, g_darkColor);
    return true;
}

// Dark letters with a light outline, or `inverted`.
bool apply_outlined_map_text(RC::Unreal::UObject* text, bool inverted, std::int32_t leastOutline = 2) {
    std::vector<std::byte> font;
    if (!copy_text_font(text, font)) return false;
    std::int32_t outline = 0;
    std::memcpy(&outline, font.data() + g_layout.fontOutlineSize, sizeof(outline));
    if (outline < 0 || outline > 16) return false;
    outline = std::max(outline, leastOutline);
    std::memcpy(font.data() + g_layout.fontOutlineSize, &outline, sizeof(outline));
    const auto& edge = inverted ? g_darkColor : g_lightColor;
    std::memcpy(font.data() + g_layout.fontOutlineColor, edge.data(), sizeof(edge));
    set_text_style(text, font, inverted ? g_lightColor : g_darkColor);
    return true;
}

// Copies what a border is filled with, to give it back with changes.
bool copy_background(RC::Unreal::UObject* border, std::vector<std::byte>& brush) {
    if (!border || !g_layout.ready) return false;
    brush.resize(g_layout.brushSize);
    return safe_copy(brush.data(), border->GetValuePtrByPropertyNameInChain<void>(STR("Background")), brush.size());
}

// Fills a border evenly, with square corners.
bool set_plate_brush(RC::Unreal::UObject* border, const std::array<float, 4>& colour) {
    std::vector<std::byte> brush;
    if (!copy_background(border, brush)) return false;
    brush[g_layout.brushDrawAs] = std::byte{4};   // a rounded box, which needs no picture
    brush[g_layout.brushTintRule] = std::byte{0}; // this colour, not an inherited one
    std::memcpy(brush.data() + g_layout.brushTintColor, colour.data(), sizeof(colour));
    std::memset(brush.data() + g_layout.brushCornerRadii, 0, g_layout.brushCornerRadiiSize);
    std::memset(brush.data() + g_layout.brushOutlineWidth, 0, sizeof(float));
    border->ProcessEvent(g_borderSetBrushFn, brush.data());
    return true;
}

// Puts a widget into one that holds a single one, such as a border.
bool set_content(RC::Unreal::UObject* holder, RC::Unreal::UObject* content) {
    CanvasAddChildParams args{content, nullptr};
    holder->ProcessEvent(g_setContentFn, &args);
    return args.result != nullptr;
}

// A widget's place in a canvas panel: position, size and anchors, and its layer.
struct CanvasPlace {
    std::vector<std::byte> layout;
    std::uint8_t fitsContent = 0;
    std::int32_t layer = 0;
};

bool read_canvas_place(RC::Unreal::UObject* widget, CanvasPlace& place) {
    const auto slot = reinterpret_cast<std::uintptr_t>(canvas_slot_of(widget));
    place.layout.resize(g_layout.slotLayoutSize);
    return slot && safe_copy(place.layout.data(), reinterpret_cast<const void*>(slot + g_layout.slotLayout),
                             place.layout.size()) &&
        read_at(slot + g_layout.slotAutoSize, place.fitsContent) && read_at(slot + g_layout.slotZOrder, place.layer);
}

bool add_to_canvas(RC::Unreal::UObject* canvas, RC::Unreal::UObject* widget, CanvasPlace& place) {
    CanvasAddChildParams add{widget, nullptr};
    canvas->ProcessEvent(g_canvasAddChildFn, &add);
    if (!add.result) return false;
    add.result->ProcessEvent(g_canvasSlotSetLayoutFn, place.layout.data());
    add.result->ProcessEvent(g_canvasSlotSetAutoSizeFn, &place.fitsContent);
    add.result->ProcessEvent(g_canvasSlotSetZOrderFn, &place.layer);
    return true;
}

bool remove_child(RC::Unreal::UObject* panel, RC::Unreal::UObject* child) {
    RemoveChildParams remove{child, 0, {}};
    panel->ProcessEvent(g_panelRemoveChildFn, &remove);
    return remove.result != 0;
}

// --- Labels on the map -----------------------------------------------------------------
// The map's panel of labels; null if it is not there.
RC::Unreal::UObject* label_canvas(std::uintptr_t mapWidget) {
    RC::Unreal::UObject* canvas = nullptr;
    return mapWidget && read_at(mapWidget + kMapLabelCanvasOffset, canvas) && canvas &&
           canvas->IsA(g_panelWidgetClass) ? canvas : nullptr;
}

// A widget that the map has under this name; null if there is none.
RC::Unreal::UObject* map_part(std::uintptr_t mapWidget, const wchar_t* name) {
    auto* held = reinterpret_cast<RC::Unreal::UObject*>(mapWidget)
        ->GetValuePtrByPropertyNameInChain<RC::Unreal::UObject*>(name);
    return held ? *held : nullptr;
}

// Its labels by their number in the engine's object table, which is the low half of the
// handles in the game's records.
std::unordered_map<std::uint32_t, RC::Unreal::UObject*> canvas_children(RC::Unreal::UObject* canvas) {
    std::unordered_map<std::uint32_t, RC::Unreal::UObject*> result;
    for (auto* child : children_of(canvas, 2048)) {
        std::uint32_t number = 0;
        if (read_at(reinterpret_cast<std::uintptr_t>(child) + 0xC, number)) result[number] = child;
    }
    return result;
}

// The game's record of a label that it placed: a weak handle to the widget +0x00, its box
// +0x08, what it names +0x30 and the point on the mountain that this is at +0x38.
struct PlacedLabel {
    std::uint64_t handle; LabelBox box; int category; std::int32_t index; Vector3D anchor;
    std::uintptr_t record; // the game's own
};
// In that record: also how far the label's top left corner is from the place it belongs to,
// and whether it is on the screen.
constexpr std::size_t kPlacedLabelBytes = 104, kPlacedLabelBoxOffset = 0x08,
                      kPlacedLabelDistanceOffset = 0x50, kPlacedLabelInViewOffset = 0x60;
constexpr int kLineLabel = 1, kHubLabel = 2; // category: trail or lift, hub
std::unordered_set<std::uint64_t> g_coveredLabels; // labels hidden behind a mountain

bool read_placed_labels(std::uintptr_t mapWidget, std::vector<PlacedLabel>& result) {
    ArrayHeader placed{};
    if (!read_at(mapWidget + kMapPlacedLabelsOffset, placed) || placed.num < 0 ||
        placed.num > 1024 || placed.max < placed.num || (placed.num > 0 && !placed.data))
        return false;
    std::vector<std::array<std::byte, kPlacedLabelBytes>> records(static_cast<std::size_t>(placed.num));
    if (!records.empty() && !safe_copy(records.data(), reinterpret_cast<const void*>(placed.data),
                                       records.size() * kPlacedLabelBytes)) return false;
    result.reserve(records.size());
    for (const auto& record : records) {
        PlacedLabel label{};
        std::uint64_t key = 0;
        std::memcpy(&label.handle, record.data(), sizeof(label.handle));
        std::memcpy(&label.box, record.data() + kPlacedLabelBoxOffset, sizeof(label.box));
        std::memcpy(&key, record.data() + 0x30, sizeof(key));
        std::memcpy(&label.anchor, record.data() + 0x38, sizeof(label.anchor));
        label.category = static_cast<std::uint8_t>(key);
        label.index = static_cast<std::int32_t>(key >> 32);
        label.record = placed.data + result.size() * kPlacedLabelBytes;
        result.push_back(label);
    }
    return true;
}

// --- Labels of bowls --------------------------------------------------------------------
// The texts that are on a plate, with the plate.
using Plates = std::unordered_map<RC::Unreal::UObject*, RC::Unreal::UObject*>;
Plates g_plates;

// Puts the text of a label on a light plate with a thin dark edge: two borders, one in the
// other, that take the text's place in the label. If that fails, the text stays where it is.
bool put_on_plate(RC::Unreal::UObject* text, const Plates& before) {
    RC::Unreal::UObject* parent = nullptr;
    text->ProcessEvent(g_getParentFn, &parent);
    std::vector<std::byte> font;
    if (!parent || !copy_text_font(text, font)) return false;
    if (const auto plate = before.find(text); plate != before.end() && plate->second == parent) {
        g_plates.insert(*plate);
        return apply_plain_dark_text(text);
    }
    const bool bordered = parent->IsA(g_borderClass); // then that one becomes the edge
    auto* plate = create_widget(g_borderClass, parent);
    auto* edge = bordered ? parent : create_widget(g_borderClass, parent);
    if (!set_plate_brush(plate, g_lightColor) || !set_plate_brush(edge, g_darkColor)) return false;
    MarginParam room{3.f, 1.5f, 3.f, 1.5f}, width{1.f, 1.f, 1.f, 1.f};
    plate->ProcessEvent(g_borderSetPaddingFn, &room);
    edge->ProcessEvent(g_borderSetPaddingFn, &width);
    const auto fill = [&] { return set_content(edge, plate) && set_content(plate, text); };
    if (bordered) {
        if (!fill()) {
            set_content(edge, text);
            return false;
        }
    } else if (parent->IsA(g_canvasPanelClass)) {
        CanvasPlace place;
        if (!read_canvas_place(text, place) || !remove_child(parent, text)) return false;
        if (!add_to_canvas(parent, edge, place) || !fill()) {
            remove_child(parent, edge);
            add_to_canvas(parent, text, place);
            return false;
        }
    } else if (parent->IsA(g_contentWidgetClass)) {
        if (!set_content(parent, edge) || !fill()) {
            set_content(parent, text);
            return false;
        }
    } else {
        return false; // in a row or column, a text cannot be replaced in its place
    }
    g_plates[text] = plate;
    return apply_plain_dark_text(text);
}

// The names of all bowls: closed lines with enough points to be an area.
std::unordered_set<std::wstring> bowl_names(std::uintptr_t sourceContext) {
    std::unordered_set<std::wstring> names;
    const ArrayHeader records = source_records(sourceContext);
    for (std::int32_t i = 0; i < records.num; ++i) {
        const auto record = source_record(records, i);
        std::uint8_t shape = 1, ring = 0;
        if (!read_at(record, shape) || shape != 0 || !read_at(record + kSourceRecordRingOffset, ring) || ring != 1 ||
            read_list(record + kSourceRecordPointsOffset, kMaxCenterlineBowlPoints).num < 8) continue;
        if (auto name = plain_name(text_at(record + kSourceRecordNameOffset)); !name.empty())
            names.insert(std::move(name));
    }
    return names;
}

// Gives the labels of bowls their style, once the game has built the map.
void style_bowl_labels(std::uintptr_t mapWidget, std::uintptr_t sourceContext) {
    auto* canvas = label_canvas(mapWidget);
    std::vector<PlacedLabel> placed;
    if (map_left_alone() || !canvas || !read_placed_labels(mapWidget, placed)) return;
    const auto names = g_labelsByIndex ? std::unordered_set<std::wstring>{} : bowl_names(sourceContext);
    const auto labels = canvas_children(canvas);
    const auto before = std::exchange(g_plates, {});
    int bowls = 0, styled = 0;
    for (const auto& item : placed) {
        const auto label = labels.find(static_cast<std::uint32_t>(item.handle));
        if (item.category != kLineLabel || label == labels.end() ||
            (g_labelsByIndex && !index_is_replaced_bowl(item.index))) continue;
        for_each_text(label->second, [&](RC::Unreal::UObject* text) {
            if (!g_labelsByIndex && !names.contains(plain_name(shown_text(text)))) return;
            ++bowls;
            styled += g_textStyle == TextStyle::WhitePlate
                ? put_on_plate(text, before) : apply_outlined_map_text(text, g_textStyle == TextStyle::Inverted);
        });
    }
    static int logs = 0;
    if (logs++ < 8)
        write_status("Bowl labels: " + std::to_string(styled) + " of " + std::to_string(bowls) + " styled");
}

// Where the game goes on after it added a peak's altitude to the map.
std::uintptr_t g_peakMarkerReturn = 0;
void empty_peak_marker(RC::Unreal::UObject* marker);

// The game adds each of its labels to the map with this.
std::uintptr_t __fastcall hooked_add_map_label(std::uintptr_t panel, std::uintptr_t child) {
    if (child && !map_left_alone() && reinterpret_cast<std::uintptr_t>(_ReturnAddress()) == g_peakMarkerReturn)
        empty_peak_marker(reinterpret_cast<RC::Unreal::UObject*>(child));
    return g_originalAddMapLabel(panel, child);
}

// Set when the map gets new lines, so that names along trails are moved to match (see
// hooked_update_map_camera).
bool g_strokesInstalled = false;

// One line of the map, in 2-D map coordinates.
struct StrokePath {
    std::int32_t index = -1;
    std::vector<Vector2D> points;      // none if the line cannot be used
    std::vector<std::uint8_t> visible; // 0 where the line is behind terrain
    std::array<float, 4> color{};
};

void read_stroke_path(std::uintptr_t record, StrokePath& path) {
    ArrayHeader points{}, flags{};
    const auto read = [&] {
        if (!read_at(record, points) || !read_at(record + 0x10, flags) ||
            !read_at(record + 0x20, path.color) ||
            !read_at(record + 0x38, path.index) || path.index < 0 || !points.data ||
            points.num < 2 || points.num > 4096 || points.max < points.num) return false;
        path.points.resize(static_cast<std::size_t>(points.num));
        path.visible.assign(path.points.size(), 1);
        if (flags.num == points.num && flags.data)
            safe_copy(path.visible.data(), reinterpret_cast<const void*>(flags.data),
                      path.visible.size());
        return safe_copy(path.points.data(), reinterpret_cast<const void*>(points.data),
                         path.points.size() * sizeof(Vector2D)) &&
            std::all_of(path.points.begin(), path.points.end(), [](const Vector2D& p) {
                return std::isfinite(p.x) && std::isfinite(p.y) &&
                       std::abs(p.x) <= 1e9 && std::abs(p.y) <= 1e9; });
    };
    if (read()) return;
    path.index = -1;
    path.points.clear();
    path.visible.clear();
}

// The lines of the map as the game last projected them, in the order of its list.
struct MapLines {
    std::uintptr_t layer = 0;
    ArrayHeader strokes{};
    std::vector<StrokePath> lines;
    // The lines of bowls, if the style leaves them out. Names along trails still follow them.
    std::vector<StrokePath> bowls;
    // The same two while the distance slider sets a limit: past it, lines are out of sight.
    std::vector<StrokePath> linesInReach, bowlsInReach;
    std::uint64_t version = 0; // changes with the lines and with how much of them to show
} g_mapLines;

const std::vector<StrokePath>& lines_in_reach() {
    return g_farLimit.on && !g_mapLines.linesInReach.empty() ? g_mapLines.linesInReach : g_mapLines.lines;
}
const std::vector<StrokePath>& bowls_in_reach() {
    return g_farLimit.on && !g_mapLines.linesInReach.empty() ? g_mapLines.bowlsInReach : g_mapLines.bowls;
}

void read_map_lines(std::uintptr_t layer) {
    auto& map = g_mapLines;
    map.layer = layer;
    if (!read_stroke_list(layer, map.strokes)) map.strokes = {};
    map.lines.resize(static_cast<std::size_t>(map.strokes.num));
    for (std::size_t i = 0; i < map.lines.size(); ++i)
        read_stroke_path(map.strokes.data + i * kStrokeBytes, map.lines[i]);
    map.linesInReach.clear();
    map.bowlsInReach.clear();
    ++map.version;
}

// Makes sure that g_mapLines has the lines of this map. False if it has no stroke layer.
bool have_map_lines(std::uintptr_t mapWidget) {
    std::uintptr_t layer = 0;
    if (!read_at(mapWidget + kMapStrokeLayerOffset, layer) || !layer) return false;
    ArrayHeader strokes{};
    if (!read_stroke_list(layer, strokes)) strokes = {};
    if (layer != g_mapLines.layer || strokes != g_mapLines.strokes) read_map_lines(layer);
    return true;
}

// Takes the lines of bowls out of the map layer: without points the game draws neither the
// line nor its symbols. The game's label placement has its own copy, which stays as it is.
// Returns how many there were, or -1 if a record is not as expected.
int take_out_bowl_lines(bool keep) {
    constexpr std::int32_t none = 0;
    int count = 0;
    for (std::size_t i = 0; i < g_mapLines.lines.size(); ++i) {
        const auto record = g_mapLines.strokes.data + i * kStrokeBytes;
        std::int32_t index = -1;
        ArrayHeader points{}, flags{};
        if (!read_at(record + 0x38, index) || !read_at(record, points) || !read_at(record + 0x10, flags)) return -1;
        if (!index_is_replaced_bowl(index)) continue;
        if (points.num < 0 || points.num > 4096 || points.max < points.num || flags.num < 0 ||
            flags.num > 4096 || flags.max < flags.num ||
            !safe_copy(reinterpret_cast<void*>(record + 0x08), &none, sizeof(none)) ||
            !safe_copy(reinterpret_cast<void*>(record + 0x18), &none, sizeof(none))) return -1;
        auto& line = g_mapLines.lines[i];
        if (keep && !line.points.empty()) g_mapLines.bowls.push_back(std::move(line));
        line = {};
        ++count;
    }
    return count;
}

// How strongly to draw each line of the map, in the order of the layer's lines.
// Two things count, both in steps down from full: trails on slopes that face away from
// the camera fade, and so does everything near the limit of the distance slider.
struct LineFacing {
    std::int32_t index = -1;
    std::vector<Vector2D> points;       // the line's own, and more where it crosses the limit
    std::vector<std::uint8_t> visible;  // 0 behind terrain
    std::vector<std::uint8_t> inserted; // 1 for the added points
    std::vector<std::uint8_t> steps;    // facing + kFacingCodes * limit
};
constexpr int kFacingSteps = 4, kFacingCodes = kFacingSteps + 1, kLimitSteps = 8;
constexpr float kFacingFaintest = 0.35f;
std::vector<LineFacing> g_lineFacing;
void update_line_facing(std::uintptr_t mapWidget);

void update_shaded_bowls(std::uintptr_t mapWidget, std::uintptr_t layer,
                         const std::vector<StrokePath>& paths);

// The game hands the lines over to the stroke layer with this, once its labels are on the
// map.
std::uintptr_t __fastcall hooked_install_map_strokes(std::uintptr_t mapWidget,
                                                      std::uintptr_t output) {
    const auto result = g_originalInstallMapStrokes(mapWidget, output);
    if (!mapWidget) return result;
    g_strokesInstalled = true;
    g_mapLines.bowls.clear();
    g_lineFacing.clear(); // of the lines before these
    std::uintptr_t layer = 0;
    if (!read_at(mapWidget + kMapStrokeLayerOffset, layer)) layer = 0;
    read_map_lines(layer);
    if (const StrokeStyle style = g_strokeStyle; layer && hides_bowl_lines(style)) {
        const int count = take_out_bowl_lines(g_trailNamePosition != 0 || shades_bowls(style));
        if (shades_bowls(style)) update_shaded_bowls(mapWidget, layer, g_mapLines.bowls);
        static int logs = 0;
        if (logs < 12) {
            ++logs;
            write_status("Bowl lines left out: " + std::to_string(count));
        }
    }
    update_line_facing(mapWidget);
    return result;
}

// --- Trail names along the line -------------------------------------------
// With trail_name_position = along trail, each trail's own label is rotated
// and moved onto a straight part of its line, the line is cut around it (see
// NameGap) and the difficulty dot beside the name is hidden, unless the line
// itself is hidden and the dot is all that shows the difficulty. Trails without
// room for their name keep the game's label. With "curved", a name on a bend is
// shown as separate letters that follow it. All of this happens right after the
// game has made or moved its labels.
struct ViewportSizeParams { RC::Unreal::UObject* context; Vector2D result; };
struct ViewportScaleParams { RC::Unreal::UObject* context; float result; };
struct WidgetTransform { // FWidgetTransform
    Vector2D translation, scale{1.0, 1.0}, shear;
    float angle = 0.f; // degrees
};
static_assert(sizeof(WidgetTransform) == 0x38);

struct AlongLabelApi {
    bool ready = false;
    RC::Unreal::UFunction* setAngle = nullptr;
    RC::Unreal::UFunction* setPivot = nullptr;
    RC::Unreal::UFunction* setVisibility = nullptr;
    RC::Unreal::UFunction* getVisibility = nullptr;
    RC::Unreal::UFunction* prepass = nullptr;
    RC::Unreal::UFunction* getDesiredSize = nullptr;
    RC::Unreal::UFunction* setPosition = nullptr;
    RC::Unreal::UFunction* getViewportSize = nullptr;
    RC::Unreal::UFunction* getViewportScale = nullptr;
    RC::Unreal::UObject* layoutLibrary = nullptr;
    std::size_t visibilityOffset = 0; // UWidget::Visibility
    RC::Unreal::UFunction* setTranslation = nullptr;
    RC::Unreal::UFunction* setTransform = nullptr;
    // Optional: for keeping names off the map's legend panel.
    RC::Unreal::UFunction* getGeometry = nullptr;
    RC::Unreal::UFunction* getLocalSize = nullptr;
    RC::Unreal::UFunction* localToAbsolute = nullptr;
    RC::Unreal::UFunction* absoluteToLocal = nullptr;
    RC::Unreal::UObject* slateLibrary = nullptr;
    std::size_t geometryBytes = 0;    // FGeometry; 0 = legend avoidance is off
    std::size_t legendOffset = 0;     // UResortMapViewWidget::LegendPanel
} g_along;

// ESlateVisibility values.
constexpr std::uint8_t kCollapsed = 1, kHidden = 2, kHitTestInvisible = 3;

struct AlongLabel {
    std::uint64_t handle = 0; // weak handle in the game's placement record
    std::int32_t sourceIndex = -1;
    RC::Unreal::UObject* root = nullptr;
    RC::Unreal::UObject* slot = nullptr;
    Vector2D size{};          // area needed on the trail
    Vector2D rootSize{};      // the whole widget
    Vector2D anchor{};        // point of the widget that goes on the line
    double anchorShift = 0.0; // distance of that point from the middle of `size`
    Vector2D dotShift{};      // moves a kept dot to the left of the name
    bool keepDot = false;     // hidden bowl: the dot shows its difficulty
    std::vector<std::pair<RC::Unreal::UObject*, std::uint8_t>> dots; // original visibility
    bool dotsHidden = false;
    enum class Shown { Game, Straight, Curved } shown = Shown::Game;
    // For a curved name. Positions are within the root widget.
    struct Letter { RC::Unreal::UObject* widget; double along, width; Vector2D centre; };
    RC::Unreal::UObject* name = nullptr; // null: this name cannot be curved
    RC::Unreal::UObject* row = nullptr;  // the letters, beside the name they replace
    std::vector<Letter> letters;
    double nameWidth = 0.0;
    Vector2D dotSize{}, dotCentre{}, curvedSize{};
};
std::vector<AlongLabel> g_alongLabels;
std::uintptr_t g_alongMapWidget = 0;
// Last position of each name as a fraction of its trail, so names do not jump
// between equally good places while the camera moves.
std::unordered_map<std::int32_t, double> g_alongFractions;
int g_alongPasses = 0;

struct LabelDisc { double x, y, radius; };
struct LabelDiscs { // that cover one name
    LabelBox area = kNoBox;
    std::vector<LabelDisc> discs;
    void add(const LabelDisc& disc) {
        area = joined(area, {disc.x - disc.radius, disc.y - disc.radius,
                             disc.x + disc.radius, disc.y + disc.radius});
        discs.push_back(disc);
    }
};

void set_widget_visibility(RC::Unreal::UObject* widget, std::uint8_t visibility) {
    widget->ProcessEvent(g_along.setVisibility, &visibility);
}

void set_dots_hidden(AlongLabel& label, bool hidden) {
    if (label.dotsHidden == hidden) return;
    for (const auto& [dot, original] : label.dots)
        set_widget_visibility(dot, hidden ? kCollapsed : original);
    label.dotsHidden = hidden;
}

// Visible area in label-canvas units; empty if it cannot be determined.
std::optional<LabelBox> map_viewport(std::uintptr_t mapWidget) {
    auto* widget = reinterpret_cast<RC::Unreal::UObject*>(mapWidget);
    ViewportSizeParams size{widget, {}};
    ViewportScaleParams scale{widget, 0.f};
    g_along.layoutLibrary->ProcessEvent(g_along.getViewportSize, &size);
    g_along.layoutLibrary->ProcessEvent(g_along.getViewportScale, &scale);
    if (!(scale.result > 0.01f) || !(size.result.x > 1.0) || !(size.result.y > 1.0))
        return std::nullopt;
    return LabelBox{0.0, 0.0, size.result.x / scale.result, size.result.y / scale.result};
}

// The area of a panel on the map in label-canvas units, if it is showing.
std::optional<LabelBox> panel_area(RC::Unreal::UObject* panel, RC::Unreal::UObject* canvas) {
    const std::size_t bytes = g_along.geometryBytes;
    std::uint8_t visibility = kCollapsed;
    if (!bytes || !canvas || !panel ||
        !read_at(reinterpret_cast<std::uintptr_t>(panel) + g_along.visibilityOffset, visibility) ||
        visibility == kCollapsed || visibility == kHidden) return std::nullopt;
    // Parameters: FGeometry, then a point (if any), then the returned point.
    using Buffer = std::array<std::byte, 0x100>;
    alignas(16) Buffer panelGeometry{}, canvasGeometry{};
    panel->ProcessEvent(g_along.getGeometry, panelGeometry.data());
    canvas->ProcessEvent(g_along.getGeometry, canvasGeometry.data());
    const auto call = [&](RC::Unreal::UFunction* fn, const Buffer& geometry, const Vector2D* point) {
        alignas(16) Buffer params{};
        std::memcpy(params.data(), geometry.data(), bytes);
        if (point) std::memcpy(params.data() + bytes, point, sizeof(*point));
        g_along.slateLibrary->ProcessEvent(fn, params.data());
        Vector2D result{};
        std::memcpy(&result, params.data() + bytes + (point ? sizeof(Vector2D) : 0), sizeof(result));
        return result;
    };
    const auto to_canvas = [&](const Vector2D& local) {
        const Vector2D absolute = call(g_along.localToAbsolute, panelGeometry, &local);
        return call(g_along.absoluteToLocal, canvasGeometry, &absolute);
    };
    const Vector2D size = call(g_along.getLocalSize, panelGeometry, nullptr);
    const Vector2D canvasSize = call(g_along.getLocalSize, canvasGeometry, nullptr);
    // Not laid out yet: there is no position to avoid until the next update.
    if (!(size.x > 1.0 && size.y > 1.0 && canvasSize.x > 1.0 && canvasSize.y > 1.0))
        return std::nullopt;
    const Vector2D a = to_canvas({0.0, 0.0}), b = to_canvas(size);
    if (!(b.x > a.x && b.y > a.y)) return std::nullopt; // also rejects NaN
    return LabelBox{a.x, a.y, b.x, b.y};
}

std::optional<LabelBox> legend_area(std::uintptr_t mapWidget, RC::Unreal::UObject* canvas) {
    RC::Unreal::UObject* legend = nullptr;
    if (!read_at(mapWidget + g_along.legendOffset, legend)) return std::nullopt;
    return panel_area(legend, canvas);
}

RC::Unreal::UObject* distance_slider_panel(std::uintptr_t mapWidget); // null without one

// The game draws its labels over the legend, which shows once they are moved.
void keep_legend_on_top(std::uintptr_t mapWidget) {
    auto *root = map_part(mapWidget, STR("RootCanvas")), *legend = map_part(mapWidget, STR("LegendPanel"));
    if (map_left_alone() || !legend) return;
    RC::Unreal::UObject* legendSlot = nullptr;
    std::int32_t own = 0, highest = std::numeric_limits<std::int32_t>::min();
    for (auto* child : children_of(root, 256)) {
        auto* slot = canvas_slot_of(child);
        std::int32_t order = 0;
        if (!slot || !read_at(reinterpret_cast<std::uintptr_t>(slot) + g_layout.slotZOrder, order)) continue;
        if (child == legend) { legendSlot = slot; own = order; }
        else highest = std::max(highest, order);
    }
    if (!legendSlot || own > highest || highest > 100000) return;
    std::int32_t above = highest + 1;
    legendSlot->ProcessEvent(g_canvasSlotSetZOrderFn, &above);
    write_status("LEGEND: moved from layer " + std::to_string(own) + " to " + std::to_string(above));
}

constexpr double kNameEndMargin = 5.0; // line-free space at each end of a name

// Where a name goes. A curved name follows evenly spaced points, from left to
// right, that include the margins; a straight one has no points.
struct NamePlace {
    NameGap whole{};
    std::vector<Vector2D> curve;

    std::vector<NameGap> parts() const {
        if (curve.empty()) return {whole};
        std::vector<NameGap> result;
        result.reserve(curve.size());
        for (std::size_t i = 1; i < curve.size(); ++i) {
            const Vector2D a = curve[i - 1], b = curve[i];
            const double length = distance(a, b);
            if (length < 1e-6) continue;
            // A little overlap closes the wedges on the outside of a bend.
            result.push_back({(a.x + b.x) / 2, (a.y + b.y) / 2, (b.x - a.x) / length,
                              (b.y - a.y) / length, length / 2 + whole.halfHeight * 0.2,
                              whole.halfHeight});
        }
        return result;
    }

    // The point at a distance from the start of the curve.
    Vector2D at(double distance) const {
        const double step = whole.halfLength * 2 / static_cast<double>(curve.size() - 1);
        const double t = std::clamp(distance / step, 0.0, static_cast<double>(curve.size() - 1));
        const auto i = std::min(static_cast<std::size_t>(t), curve.size() - 2);
        const double part = t - static_cast<double>(i);
        return {curve[i].x + (curve[i + 1].x - curve[i].x) * part,
                curve[i].y + (curve[i + 1].y - curve[i].y) * part};
    }
};

// Cover a rotated or curved name with overlapping discs, for overlap tests.
LabelDiscs name_discs(const NamePlace& place, const Vector2D& size) {
    const double radius = size.y * 0.45;
    const NameGap& gap = place.whole;
    const double reach = std::max(0.0, size.x / 2 - radius);
    const int steps = std::max(1, static_cast<int>(std::ceil(reach * 2 / (radius * 1.5))));
    LabelDiscs result;
    result.discs.reserve(static_cast<std::size_t>(steps) + 1);
    for (int i = 0; i <= steps; ++i) {
        const double along = -reach + reach * 2 * i / steps;
        const Vector2D p = place.curve.empty()
            ? Vector2D{gap.cx + gap.ux * along, gap.cy + gap.uy * along}
            : place.at(gap.halfLength + along);
        result.add({p.x, p.y, radius});
    }
    return result;
}

// Map lines sampled at regular steps, so that a name can avoid junctions and
// other lines running through it.
class LineMap {
public:
    // `area` is the part of the map where names can be.
    void build(const std::vector<StrokePath>& strokes, const std::optional<LabelBox>& area) {
        constexpr double kMargin = 64.0; // names reach this far out of the area at most
        const LabelBox wide = area ? LabelBox{area->left - kMargin, area->top - kMargin,
                                              area->right + kMargin, area->bottom + kMargin}
                                   : LabelBox{-1e18, -1e18, 1e18, 1e18};
        m_unsorted.clear();
        LabelBox used = kNoBox;
        for (const auto& stroke : strokes) {
            double along = 0.0;
            for (std::size_t i = 1; i < stroke.points.size(); ++i) {
                const Vector2D a = stroke.points[i - 1], b = stroke.points[i];
                const double length = distance(a, b), start = along;
                along += length;
                if (!stroke.visible[i - 1] && !stroke.visible[i]) continue;
                if (area && (std::max(a.x, b.x) < area->left || std::min(a.x, b.x) > area->right ||
                             std::max(a.y, b.y) < area->top || std::min(a.y, b.y) > area->bottom))
                    continue;
                const int steps = std::clamp(static_cast<int>(std::ceil(length / kStep)), 1, 2000);
                for (int k = 0; k < steps; ++k) {
                    const double t = (k + 0.5) / steps;
                    const Sample sample{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t,
                                        start + length * t, &stroke};
                    if (sample.x < wide.left || sample.x > wide.right ||
                        sample.y < wide.top || sample.y > wide.bottom) continue;
                    used = joined(used, {sample.x, sample.y, sample.x, sample.y});
                    m_unsorted.push_back(sample);
                }
            }
        }
        // Sort them by the square of the map they are in.
        m_corner = {used.left, used.top};
        m_columns = m_unsorted.empty() ? 1 : cell(used.right - used.left, kMostCells) + 1;
        m_rows = m_unsorted.empty() ? 1 : cell(used.bottom - used.top, kMostCells) + 1;
        m_starts.assign(static_cast<std::size_t>(m_columns * m_rows) + 1, 0);
        for (const auto& sample : m_unsorted) ++m_starts[index_of(sample)];
        for (std::size_t i = 1; i < m_starts.size(); ++i) m_starts[i] += m_starts[i - 1];
        m_samples.resize(m_unsorted.size());
        for (const auto& sample : m_unsorted) m_samples[--m_starts[index_of(sample)]] = sample;
    }

    // Length of line inside a name's area, leaving out the part of its own
    // trail that the name replaces (from `from` to `to` along that trail).
    double inside(const NameGap& gap, const StrokePath& own, double from, double to) const {
        const LabelBox box = box_around(gap);
        const int left = column(box.left), right = column(box.right);
        int count = 0;
        for (int y = row(box.top); y <= row(box.bottom); ++y) {
            // The squares of a row follow each other.
            const auto end = m_starts[static_cast<std::size_t>(y * m_columns + right) + 1];
            for (auto i = m_starts[static_cast<std::size_t>(y * m_columns + left)]; i < end; ++i) {
                const auto& sample = m_samples[i];
                if (sample.stroke == &own && sample.along >= from && sample.along <= to) continue;
                if (inside_gap(gap, sample.x, sample.y, 0.0)) ++count;
            }
        }
        return count * kStep;
    }

private:
    static constexpr double kStep = 4.0, kCell = 32.0;
    static constexpr int kMostCells = 255; // the last one takes everything beyond
    struct Sample { double x, y, along; const StrokePath* stroke; };
    static int cell(double v, int last) {
        return static_cast<int>(std::clamp(v / kCell, 0.0, static_cast<double>(last)));
    }
    int column(double x) const { return cell(x - m_corner.x, m_columns - 1); }
    int row(double y) const { return cell(y - m_corner.y, m_rows - 1); }
    std::size_t index_of(const Sample& sample) const {
        return static_cast<std::size_t>(row(sample.y) * m_columns + column(sample.x));
    }
    Vector2D m_corner{};
    int m_columns = 1, m_rows = 1;
    std::vector<Sample> m_unsorted, m_samples;
    std::vector<std::uint32_t> m_starts; // of each square in m_samples, and the end
};

enum class AlongResult { Placed, TooShort, NoRoom, Crowded };

// What a name has to keep clear of. `lines` supplies the LineMap on demand:
// it is only needed when a new position has to be found.
struct AlongSurroundings {
    std::optional<LabelBox> viewport;
    std::vector<LabelBox> boxes;   // labels that keep the game's position
    std::vector<LabelDiscs> names; // already placed along a trail
    std::function<const LineMap&()> lines;
};

// A trail's line as evenly spaced points, smoothed so that letters do not
// wobble over small kinks.
struct SmoothLine {
    std::vector<Vector2D> points;
    std::vector<double> along; // distance along the real line
    std::vector<double> off;   // distance from the real line
    std::vector<std::uint8_t> visible;
};

SmoothLine smooth_line(const StrokePath& stroke, double length, double reach) {
    const std::size_t count = std::clamp<std::size_t>(static_cast<std::size_t>(length / 3.0), 8, 4000);
    const double step = length / static_cast<double>(count);
    SmoothLine line;
    std::vector<Vector2D> real;
    real.reserve(count + 1);
    line.along.reserve(count + 1);
    line.visible.reserve(count + 1);
    line.off.reserve(count + 1);
    std::size_t segment = 1;
    double start = 0.0;
    const auto& path = stroke.points;
    const auto segment_length = [&] { return distance(path[segment - 1], path[segment]); };
    double size = segment_length();
    for (std::size_t i = 0; i <= count; ++i) {
        const double s = step * static_cast<double>(i);
        while (segment + 1 < path.size() && start + size < s) {
            start += size;
            ++segment;
            size = segment_length();
        }
        const double t = size > 1e-9 ? std::clamp((s - start) / size, 0.0, 1.0) : 0.0;
        real.push_back({path[segment - 1].x + (path[segment].x - path[segment - 1].x) * t,
                        path[segment - 1].y + (path[segment].y - path[segment - 1].y) * t});
        line.along.push_back(s);
        line.visible.push_back(stroke.visible[t < 0.5 ? segment - 1 : segment]);
    }
    line.points = real;
    const auto window = static_cast<std::size_t>(std::max(1.0, reach / step));
    std::vector<Vector2D> sum(count + 2);
    for (int pass = 0; pass < 2; ++pass) {
        for (std::size_t i = 0; i <= count; ++i)
            sum[i + 1] = {sum[i].x + line.points[i].x, sum[i].y + line.points[i].y};
        for (std::size_t i = 0; i <= count; ++i) {
            const std::size_t w = std::min({window, i, count - i}); // keeps both ends in place
            const double n = static_cast<double>(w * 2 + 1);
            line.points[i] = {(sum[i + w + 1].x - sum[i - w].x) / n,
                              (sum[i + w + 1].y - sum[i - w].y) / n};
        }
    }
    for (std::size_t i = 0; i <= count; ++i)
        line.off.push_back(distance(line.points[i], real[i]));
    return line;
}

// Find the best stretch of a trail for a name of the given size: a straight
// one, or with `curved` also one with gentle bends.
// With keepPrevious (camera moving) a previous position is kept while it still
// fits; otherwise it only gives way to a clearly better one.
AlongResult choose_along_position(const StrokePath& stroke, const Vector2D& size,
                                  bool curved, double previousFraction, bool keepPrevious,
                                  const AlongSurroundings& around,
                                  NamePlace& place, double& fraction) {
    constexpr double kMaximumBend = 0.8;     // of the name's height
    constexpr double kGoodLineEnd = 40.0;    // line that should remain beyond the name
    constexpr double kPreviousAdvantage = 0.25;
    const double half = size.x / 2 + kNameEndMargin;
    if (around.viewport) { // a name has to be on the screen as a whole
        LabelBox box = kNoBox;
        for (const auto& p : stroke.points) box = joined(box, {p.x, p.y, p.x, p.y});
        if (!overlap(box, *around.viewport)) return AlongResult::NoRoom;
    }
    std::vector<double> along; // of each point
    distances_along(stroke.points, along);
    double length = along.back();
    // Leave some line showing at both ends of the name.
    const auto too_short = [&] { return !std::isfinite(length) || length < half * 2 * 1.2; };
    if (too_short()) return AlongResult::TooShort;
    SmoothLine smooth;
    if (curved) {
        smooth = smooth_line(stroke, length, size.y * 0.8);
        distances_along(smooth.points, along);
        length = along.back();
        if (too_short()) return AlongResult::TooShort;
    }
    const auto& path = curved ? smooth.points : stroke.points;
    const auto& visible = curved ? smooth.visible : stroke.visible;

    // Aim for the middle of the part of the trail that can be seen.
    double middle = length / 2, shown = length;
    {
        double first = -1.0, last = -1.0;
        for (std::size_t i = 0; i < path.size(); ++i) {
            const auto& p = path[i];
            if (!visible[i] || (around.viewport &&
                (p.x < around.viewport->left || p.x > around.viewport->right ||
                 p.y < around.viewport->top || p.y > around.viewport->bottom))) continue;
            if (first < 0.0) first = along[i];
            last = along[i];
        }
        if (last - first > half * 2) {
            middle = (first + last) / 2;
            shown = last - first;
        }
    }

    const auto point_at = [&](double s) -> Vector2D {
        const auto upper = std::upper_bound(along.begin(), along.end(), s);
        const std::size_t i = std::clamp<std::size_t>(
            static_cast<std::size_t>(upper - along.begin()), 1, path.size() - 1);
        const double step = along[i] - along[i - 1];
        const double t = step > 1e-9 ? std::clamp((s - along[i - 1]) / step, 0.0, 1.0) : 0.0;
        return {path[i - 1].x + (path[i].x - path[i - 1].x) * t,
                path[i - 1].y + (path[i].y - path[i - 1].y) * t};
    };
    struct Candidate { double s, score; NamePlace place; };
    // Where a name centred at distance s would go, if the trail is straight
    // enough there. The score (lower is better) leaves out other map lines.
    const auto evaluate_straight = [&](double s) -> std::optional<Candidate> {
        const Vector2D a = point_at(s - half), b = point_at(s + half);
        const double chord = distance(a, b);
        if (chord < half * 2 * 0.9) return std::nullopt;
        double ux = (b.x - a.x) / chord, uy = (b.y - a.y) / chord;
        double low = 0.0, high = 0.0;
        int inside = 0, covered = 0;
        for (std::size_t i = static_cast<std::size_t>(
                 std::lower_bound(along.begin(), along.end(), s - half) - along.begin());
             i < path.size() && along[i] <= s + half; ++i) {
            const double off = (path[i].y - a.y) * ux - (path[i].x - a.x) * uy;
            low = std::min(low, off);
            high = std::max(high, off);
            ++inside;
            if (!visible[i]) ++covered;
        }
        // Not where the line itself is left out.
        if ((hides_covered() || g_farLimit.on) && covered * 4 > inside) return std::nullopt;
        const double bend = high - low;
        if (bend > size.y * kMaximumBend) return std::nullopt;
        const double shift = (low + high) / 2;
        const double cx = (a.x + b.x) / 2 - uy * shift, cy = (a.y + b.y) / 2 + ux * shift;
        // Never upside down.
        if (ux < 0.0) { ux = -ux; uy = -uy; }
        if (around.viewport) {
            const double ex = half * ux + size.y / 2 * std::abs(uy);
            const double ey = half * std::abs(uy) + size.y / 2 * ux;
            if (cx - ex < around.viewport->left || cx + ex > around.viewport->right ||
                cy - ey < around.viewport->top || cy + ey > around.viewport->bottom)
                return std::nullopt;
        }
        const double lineEnd = std::min(s - half, length - s - half);
        const double score = bend / size.y                       // straight
            + 0.8 * std::abs(s - middle) / shown                 // central
            + 0.6 * std::max(0.0, 1.0 - lineEnd / kGoodLineEnd)  // line on both sides
            + 0.15 * std::abs(uy)                                // easy to read
            + (inside ? static_cast<double>(covered) / inside : 0.0);
        return Candidate{s, score, {{cx, cy, ux, uy, half, size.y / 2}, {}}};
    };
    // The same for a name that bends with the trail.
    const auto evaluate_curved = [&](double s) -> std::optional<Candidate> {
        constexpr double kSharpestTurn = 0.35; // radians over half the name's height
        constexpr double kFurthestOff = 0.6;   // of the name's height, from the real line
        constexpr double kFurthestBack = -0.35; // a little past vertical
        const int steps = std::max(2, static_cast<int>(std::ceil(half * 2 / (size.y * 0.5))));
        const double r = size.y / 2;
        std::vector<Vector2D> curve;
        curve.reserve(static_cast<std::size_t>(steps) + 1);
        for (int i = 0; i <= steps; ++i) {
            const Vector2D p = point_at(s - half + half * 2 * i / steps);
            if (around.viewport && (p.x - r < around.viewport->left || p.x + r > around.viewport->right ||
                                    p.y - r < around.viewport->top || p.y + r > around.viewport->bottom))
                return std::nullopt;
            curve.push_back(p);
        }
        if (curve.back().x < curve.front().x) std::reverse(curve.begin(), curve.end());
        const Vector2D a = curve.front(), b = curve.back();
        const double chord = distance(a, b);
        if (chord < half) return std::nullopt;
        const double ux = (b.x - a.x) / chord, uy = (b.y - a.y) / chord;
        double sharpest = 0.0, turned = 0.0, steep = 0.0, bow = 0.0, before = 0.0;
        for (std::size_t i = 1; i < curve.size(); ++i) {
            const double dx = curve[i].x - curve[i - 1].x, dy = curve[i].y - curve[i - 1].y;
            const double step = std::sqrt(dx * dx + dy * dy);
            // Never upside down, and never turning back on itself.
            if (step < 1e-6 || dx / step < kFurthestBack || (dx * ux + dy * uy) / step < 0.35)
                return std::nullopt;
            const double angle = std::atan2(dx * -uy + dy * ux, dx * ux + dy * uy); // from the chord
            if (i > 1) {
                sharpest = std::max(sharpest, std::abs(angle - before));
                turned += std::abs(angle - before);
            }
            before = angle;
            steep += std::abs(dy) / step / steps;
            bow = std::max(bow, std::abs((curve[i].y - a.y) * ux - (curve[i].x - a.x) * uy));
        }
        if (sharpest > kSharpestTurn) return std::nullopt;
        double off = 0.0;
        int inside = 0, covered = 0;
        for (std::size_t i = static_cast<std::size_t>(
                 std::lower_bound(along.begin(), along.end(), s - half) - along.begin());
             i < path.size() && along[i] <= s + half; ++i) {
            off = std::max(off, smooth.off[i]);
            ++inside;
            if (!visible[i]) ++covered;
        }
        if (off > size.y * kFurthestOff || ((hides_covered() || g_farLimit.on) && covered * 4 > inside))
            return std::nullopt;
        const double lineEnd = std::min(s - half, length - s - half);
        const double score = 1.6 * sharpest + 0.25 * turned + 0.5 * off / size.y
            + 0.8 * std::abs(s - middle) / shown
            + 0.6 * std::max(0.0, 1.0 - lineEnd / kGoodLineEnd)
            + 0.15 * steep
            + (inside ? static_cast<double>(covered) / inside : 0.0);
        NamePlace result{{(a.x + b.x) / 2, (a.y + b.y) / 2, ux, uy, half, size.y / 2}, {}};
        if (bow > 1.0) result.curve = std::move(curve); // otherwise as good as straight
        return Candidate{s, score, std::move(result)};
    };
    const auto evaluate = [&](double s) { return curved ? evaluate_curved(s) : evaluate_straight(s); };
    const auto blocked = [&](const NamePlace& g) {
        const auto name = name_discs(g, size);
        for (const auto& box : around.boxes) {
            if (!overlap(name.area, box)) continue;
            for (const auto& own : name.discs) {
                const double dx = std::max({box.left - own.x, 0.0, own.x - box.right});
                const double dy = std::max({box.top - own.y, 0.0, own.y - box.bottom});
                if (dx * dx + dy * dy < own.radius * own.radius) return true;
            }
        }
        for (const auto& other : around.names) {
            if (!overlap(name.area, other.area)) continue;
            for (const auto& own : name.discs)
                for (const auto& disc : other.discs) {
                    const double r = disc.radius + own.radius;
                    const double dx = disc.x - own.x, dy = disc.y - own.y;
                    if (dx * dx + dy * dy < r * r) return true;
                }
        }
        return false;
    };
    const auto take = [&](const Candidate& c) {
        place = c.place;
        fraction = c.s / length;
        return AlongResult::Placed;
    };
    std::optional<Candidate> previous;
    if (previousFraction >= 0.0) {
        previous = evaluate(std::clamp(previousFraction * length, half, length - half));
        if (previous && blocked(previous->place)) previous.reset();
        if (previous && keepPrevious) return take(*previous);
    }
    std::vector<Candidate> candidates;
    const int samples = std::clamp(static_cast<int>(length / 8.0), 8, 80);
    for (int i = 0; i <= samples; ++i) {
        if (auto c = evaluate(half + (length - half * 2) * i / samples))
            candidates.push_back(std::move(*c));
    }
    if (candidates.empty() && !previous) return AlongResult::NoRoom;
    // A line crossing the name at right angles costs about 0.4.
    const LineMap& lines = around.lines();
    const auto add_lines = [&](Candidate& c) {
        double from = c.s - half, to = c.s + half;
        if (curved) { // `lines` uses distances along the real line
            const auto real = [&](double s) {
                const auto found = std::lower_bound(along.begin(), along.end(), s);
                return smooth.along[std::min(static_cast<std::size_t>(found - along.begin()),
                                             smooth.along.size() - 1)];
            };
            from = real(from);
            to = real(to);
        }
        double crossed = 0.0;
        for (const auto& part : c.place.parts())
            crossed += lines.inside(part, stroke, from - size.y, to + size.y);
        c.score += std::min(1.5, 0.4 * crossed / size.y);
    };
    for (auto& c : candidates) add_lines(c);
    if (previous) add_lines(*previous);
    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate& a, const Candidate& b) { return a.score < b.score; });
    for (const auto& c : candidates) {
        if (previous && previous->score <= c.score + kPreviousAdvantage) return take(*previous);
        if (!blocked(c.place)) return take(c);
    }
    return previous ? take(*previous) : AlongResult::Crowded;
}

// --- Looking things up in the world ------------------------------------------
struct ProjectParams {
    RC::Unreal::UObject* player; Vector3D world; Vector2D screen;
    bool viewportRelative; bool result;
};
struct CameraManagerParams {
    RC::Unreal::UObject* context; std::int32_t player; std::int32_t pad;
    RC::Unreal::UObject* result;
};
struct WorldSubsystemParams {
    RC::Unreal::UObject* context; RC::Unreal::UClass* type; RC::Unreal::UObject* result;
};
static_assert(sizeof(CameraManagerParams) == 24 && sizeof(WorldSubsystemParams) == 24);

struct WorldApi {
    RC::Unreal::UFunction* getOwningPlayer = nullptr;
    RC::Unreal::UFunction* getCameraManager = nullptr;
    RC::Unreal::UFunction* getCameraLocation = nullptr;
    RC::Unreal::UFunction* getCameraRotation = nullptr;
    RC::Unreal::UFunction* project = nullptr;
    RC::Unreal::UObject* gameplay = nullptr;
    bool projectionReady = false;
    // Trail register (UTrailMapSubsystem::RegisteredTrails) and FTrailInfo.
    RC::Unreal::UFunction* getSubsystem = nullptr;
    RC::Unreal::UObject* subsystemLibrary = nullptr;
    RC::Unreal::UClass* trailMapClass = nullptr;
    std::size_t trails = 0, trailSize = 0, name = 0, curveStart = 0, groomed = 0, night = 0;
    std::size_t length = 0; // 0 = not found: lengths are measured instead
    bool trailsReady = false;
    // UTrailMapSubsystem::TrailNodes and FTrailNode: where trails meet.
    std::size_t junctions = 0, junctionSize = 0, junctionPosition = 0, junctionTrails = 0;
    bool junctionsReady = false;
} g_world;

// The player camera as a simple perspective projection into map units.
struct MapCamera {
    Vector3D origin{}, forward{}, right{}, up{};
    Vector2D centre{}, scale{}; // scale: map units per unit of tangent
    bool operator==(const MapCamera&) const = default;
    static double dot(const Vector3D& a, const Vector3D& b) {
        return a.x * b.x + a.y * b.y + a.z * b.z;
    }
    double depth(const Vector3D& p) const {
        return dot({p.x - origin.x, p.y - origin.y, p.z - origin.z}, forward);
    }
    Vector2D project(const Vector3D& p) const {
        const Vector3D d{p.x - origin.x, p.y - origin.y, p.z - origin.z};
        const double z = dot(d, forward);
        return {centre.x + scale.x * dot(d, right) / z, centre.y - scale.y * dot(d, up) / z};
    }
};

std::optional<MapCamera> map_camera(std::uintptr_t mapWidget) {
    if (!g_world.projectionReady || !g_along.ready) return std::nullopt;
    auto* widget = reinterpret_cast<RC::Unreal::UObject*>(mapWidget);
    RC::Unreal::UObject* player = nullptr;
    widget->ProcessEvent(g_world.getOwningPlayer, &player);
    CameraManagerParams manager{widget, 0, 0, nullptr};
    g_world.gameplay->ProcessEvent(g_world.getCameraManager, &manager);
    ViewportScaleParams scale{widget, 0.f};
    g_along.layoutLibrary->ProcessEvent(g_along.getViewportScale, &scale);
    if (!player || !manager.result || !(scale.result > 0.01f)) return std::nullopt;
    MapCamera camera;
    Vector3D rotation{}; // pitch, yaw, roll in degrees
    manager.result->ProcessEvent(g_world.getCameraLocation, &camera.origin);
    manager.result->ProcessEvent(g_world.getCameraRotation, &rotation);
    constexpr double kRadians = std::numbers::pi / 180.0; // in a degree
    const double sp = std::sin(rotation.x * kRadians), cp = std::cos(rotation.x * kRadians);
    const double sy = std::sin(rotation.y * kRadians), cy = std::cos(rotation.y * kRadians);
    const double sr = std::sin(rotation.z * kRadians), cr = std::cos(rotation.z * kRadians);
    camera.forward = {cp * cy, cp * sy, sp};
    camera.right = {sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp};
    camera.up = {-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp};
    // Let the engine project three directions; that covers the field of view,
    // aspect ratio and screen scaling without assuming any of them.
    constexpr double kDistance = 10000.0, kTangent = 0.2;
    const auto screen = [&](double x, double y) -> std::optional<Vector2D> {
        ProjectParams params{player, {
            camera.origin.x + kDistance * (camera.forward.x + camera.right.x * x + camera.up.x * y),
            camera.origin.y + kDistance * (camera.forward.y + camera.right.y * x + camera.up.y * y),
            camera.origin.z + kDistance * (camera.forward.z + camera.right.z * x + camera.up.z * y)},
            {}, false, false};
        g_world.gameplay->ProcessEvent(g_world.project, &params);
        if (!params.result) return std::nullopt;
        return Vector2D{params.screen.x / scale.result, params.screen.y / scale.result};
    };
    const auto middle = screen(0.0, 0.0), side = screen(kTangent, 0.0), top = screen(0.0, kTangent);
    if (!middle || !side || !top) return std::nullopt;
    camera.centre = *middle;
    camera.scale = {(side->x - middle->x) / kTangent, (middle->y - top->y) / kTangent};
    if (!(camera.scale.x > 1.0 && camera.scale.y > 1.0)) return std::nullopt; // also rejects NaN
    return camera;
}

// The way down from the hub under the mouse: see "Easiest way down". A part of it is a
// trail or bowl that it uses.
struct WayDownPart {
    bool bowl = false;
    std::vector<Vector3D> line;
    std::vector<double> along;
    std::vector<std::pair<double, double>> ranges; // the parts of the line to ski
    std::vector<Vector2D> projected;               // the line on the map

    bool covers(const Vector2D& p) const {
        if (bowl || projected.size() != line.size()) return true;
        double best = std::numeric_limits<double>::infinity(), at = 0.0; // squared; along the line
        for (std::size_t i = 1; i < projected.size(); ++i) {
            const Vector2D a = projected[i - 1], b = projected[i];
            if (a.x > 1e11 || b.x > 1e11) continue;
            const double dx = b.x - a.x, dy = b.y - a.y, length = dx * dx + dy * dy;
            const double t = length > 1e-9
                ? std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / length, 0.0, 1.0) : 0.0;
            const double x = a.x + dx * t - p.x, y = a.y + dy * t - p.y, off = x * x + y * y;
            if (off < best) { best = off; at = along[i - 1] + (along[i] - along[i - 1]) * t; }
        }
        return std::any_of(ranges.begin(), ranges.end(), [&](const auto& range) {
            return at >= range.first - 100.0 && at <= range.second + 100.0; }); // within 1 m
    }
};
struct WayEnd {
    std::wstring name;   // the hub it goes to
    double length = 0.0; // centimetres
    int hardest = 0;     // 0 green, 1 blue, 2 red, 3 black
    bool closed = false; // some of it is
};
struct WayDown {
    bool active = false;
    std::uintptr_t mapWidget = 0, layer = 0;
    std::int32_t start = -1, goal = -1; // hubs
    std::vector<WayEnd> ends;           // there may be a way to several hubs
    std::size_t choice = 0;             // the one that is lit
    std::unordered_map<std::int32_t, WayDownPart> parts; // by source-record index
    std::optional<MapCamera> camera;    // its lines on the map are projected with
    std::uint64_t version = 0;          // of those
} g_wayDown;
// Which of the ways from a hub is shown. They take turns while the mouse is on it.
struct WayTurn {
    std::int32_t start = -1;
    std::size_t choice = 0;
    std::chrono::steady_clock::time_point since{};
} g_wayTurn;

// --- Shaded bowls -------------------------------------------------------------
// The shaded styles leave out a bowl's line and fill its area instead. The map's data
// has the line down its middle in place of its outline, so the outline is projected
// here, with the player's camera as for the game's own lines.
//
// The game's own area painter (used for terrain parks) is called with a small
// placeholder, and its triangles are exchanged for the bowls' mesh on their way
// to the engine. That allows a different strength at every corner, which fades
// the edges out.
struct BowlRing {
    std::int32_t index = -1;
    std::vector<Vector3D> points;
    bool operator==(const BowlRing&) const = default;
};
std::vector<BowlRing> g_bowlRings; // outlines of the replaced bowls
std::uint64_t g_bowlRingsVersion = 0; // changes with them
// Terrain parks behind mountains. The game paints a park's area even where a mountain is
// in front of it, but it marks which points of every line are behind terrain. The area
// takes those marks from the nearest point of a park trail.
std::unordered_set<std::int32_t> g_parkRecords; // the parks' trail records
struct ParkLine { std::vector<Vector2D> points; std::vector<std::uint8_t> visible; };
std::vector<ParkLine> g_parkLines; // where they are on the map now
std::uint64_t g_parkLinesVersion = 0; // of g_mapLines; 0 = to be read again
// What of a park's area is in sight, corner by corner. Kept until the lines change.
struct AreaInSight {
    std::vector<Vector2D> corners;
    std::vector<float> strength; // 0 behind terrain
    std::size_t hidden = 0;
};
std::vector<AreaInSight> g_areasInSight;
thread_local const std::vector<float>* t_areaStrength = nullptr; // per corner, while one is drawn

// The game's filled-area record.
struct MapArea {
    std::uintptr_t points = 0;
    std::int32_t num = 0, max = 0;
    std::array<float, 4> color{};
    std::int32_t index = -1;
    std::int32_t pad = 0;
};
static_assert(sizeof(MapArea) == 40);
// Triangles for a shaded area, with a strength from 0 to 1 at each corner.
struct AreaMesh {
    std::vector<Vector2D> points;
    std::vector<float> strength;
    std::vector<std::int32_t> owner; // source index of the bowl at each corner
    std::vector<std::uint32_t> indices;
    std::uint32_t add(const Vector2D& p, float s, std::int32_t bowl = -1) {
        points.push_back(p);
        strength.push_back(s);
        owner.push_back(bowl);
        return static_cast<std::uint32_t>(points.size() - 1);
    }
    void triangle(std::uint32_t a, std::uint32_t b, std::uint32_t c) {
        indices.insert(indices.end(), {a, b, c});
    }
};

// Hatching: stripes rising to the right, in map units across the stripes.
constexpr double kStripeWidth = 10.4, kStripePeriod = 27.0, kHalfRoot = 0.70710678118654752440;
double across_stripes(const Vector2D& p) { return (p.x + p.y) * kHalfRoot; }

// A bowl's outline on the map. `group` is the number of the mesh it goes into.
struct SoftRing {
    std::vector<Vector2D> points;
    std::int32_t index = -1;
    std::size_t group = 0;
};

// One mesh per group for all outlines inside `area`, fading out across their
// edges. Where outlines overlap the stronger one counts, so nothing is tinted twice.
// With `stripes` (the position of any one stripe) only stripes are filled. The
// grid then runs along them, so that they have straight, smooth sides.
std::vector<AreaMesh> fill_soft(std::vector<SoftRing> rings, std::size_t groups, LabelBox area,
                                std::optional<double> stripes) {
    std::vector<AreaMesh> meshes(groups);
    if (stripes) {
        // Turn everything by 45 degrees; corners are turned back at the end.
        for (auto& ring : rings)
            for (auto& p : ring.points) p = {(p.x - p.y) * kHalfRoot, across_stripes(p)};
        area = {(area.left - area.bottom) * kHalfRoot, (area.left + area.top) * kHalfRoot,
                (area.right - area.top) * kHalfRoot, (area.right + area.bottom) * kHalfRoot};
    }
    const double width = area.right - area.left, height = area.bottom - area.top;
    if (!(width > 1.0 && height > 1.0 && width < 1e5 && height < 1e5)) return meshes;
    const double cell = std::max(stripes ? 6.0 : 5.0, std::sqrt(width * height / 150000.0));
    const double left = area.left - cell;
    const int nx = static_cast<int>(width / cell) + 4;
    // Grid rows: evenly spaced, or a few per stripe with nothing in between.
    struct Row { double y; float strength; bool gapBelow; };
    std::vector<Row> rows;
    if (stripes) {
        constexpr double kSmooth = 1.5; // blends the stripe's sides into the map
        double y = *stripes + std::floor((area.top - *stripes) / kStripePeriod) * kStripePeriod;
        for (; y < area.bottom && rows.size() < 4000; y += kStripePeriod) {
            rows.push_back({y, 0.f, false});
            rows.push_back({y + kSmooth, 1.f, false});
            rows.push_back({y + kStripeWidth / 2, 1.f, false});
            rows.push_back({y + kStripeWidth - kSmooth, 1.f, false});
            rows.push_back({y + kStripeWidth, 0.f, true});
        }
    } else {
        for (double y = area.top - cell; y < area.bottom + 2 * cell; y += cell)
            rows.push_back({y, 1.f, false});
    }
    const int ny = static_cast<int>(rows.size());
    const auto at = [nx](int x, int y) {
        return static_cast<std::size_t>(y) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(x);
    };
    const auto column = [&](double x) { return std::clamp((x - left) / cell, 0.0, nx - 1.0); };
    // The rows from `low` to `high`, as first and one past the last.
    const auto row_range = [&](double low, double high) {
        const auto before = [](const Row& r, double y) { return r.y < y; };
        const auto first = std::lower_bound(rows.begin(), rows.end(), low, before);
        const auto last = std::lower_bound(first, rows.end(), high, before);
        return std::pair{static_cast<int>(first - rows.begin()), static_cast<int>(last - rows.begin())};
    };
    const std::size_t total = static_cast<std::size_t>(nx) * static_cast<std::size_t>(ny);
    std::vector<float> field(total, 0.f), nearest(total, 0.f);
    std::vector<std::int32_t> strongest(total, -1); // ring that set each field value
    std::vector<std::pair<double, int>> crossings;
    for (std::size_t r = 0; r < rings.size(); ++r) {
        const auto& ring = rings[r].points;
        const std::size_t n = ring.size();
        double twiceArea = 0.0;
        LabelBox box{1e18, 1e18, -1e18, -1e18};
        for (std::size_t i = 0; i < n; ++i) {
            const auto& a = ring[i];
            const auto& b = ring[(i + 1) % n];
            twiceArea += a.x * b.y - b.x * a.y;
            box = {std::min(box.left, a.x), std::min(box.top, a.y),
                   std::max(box.right, a.x), std::max(box.bottom, a.y)};
        }
        // Larger areas fade over a wider band.
        const double fade = std::clamp(0.12 * std::sqrt(std::abs(twiceArea) / 2), 14.0, 26.0);
        const int x0 = static_cast<int>(column(box.left - fade)), x1 = static_cast<int>(std::ceil(column(box.right + fade)));
        const auto [y0, y1] = row_range(box.top - fade, box.bottom + fade);
        const float reach = static_cast<float>(fade * fade);
        for (int y = y0; y < y1; ++y)
            std::fill(nearest.begin() + static_cast<std::ptrdiff_t>(at(x0, y)),
                      nearest.begin() + static_cast<std::ptrdiff_t>(at(x1, y)) + 1, reach);
        // Squared distance to the outline, only for grid points close to it.
        for (std::size_t i = 0; i < n; ++i) {
            const auto& a = ring[i];
            const auto& b = ring[(i + 1) % n];
            const double dx = b.x - a.x, dy = b.y - a.y, squared = dx * dx + dy * dy;
            const auto [r0, r1] = row_range(std::min(a.y, b.y) - fade, std::max(a.y, b.y) + fade);
            for (int y = r0; y < r1; ++y) {
                const double py = rows[static_cast<std::size_t>(y)].y;
                double t0 = 0.0, t1 = 1.0; // the part of this side within reach of the row
                if (std::abs(dy) > 1e-9) {
                    t0 = std::clamp((py - fade - a.y) / dy, 0.0, 1.0);
                    t1 = std::clamp((py + fade - a.y) / dy, 0.0, 1.0);
                }
                const double xa = a.x + dx * t0, xb = a.x + dx * t1;
                const int c0 = static_cast<int>(column(std::min(xa, xb) - fade));
                const int c1 = static_cast<int>(std::ceil(column(std::max(xa, xb) + fade)));
                for (int x = c0; x <= c1; ++x) {
                    const double px = left + x * cell;
                    const double t = squared > 1e-12
                        ? std::clamp(((px - a.x) * dx + (py - a.y) * dy) / squared, 0.0, 1.0) : 0.0;
                    const double ex = px - (a.x + dx * t), ey = py - (a.y + dy * t);
                    auto& value = nearest[at(x, y)];
                    value = std::min(value, static_cast<float>(ex * ex + ey * ey));
                }
            }
        }
        for (int y = y0; y < y1; ++y) {
            const double py = rows[static_cast<std::size_t>(y)].y;
            crossings.clear();
            for (std::size_t i = 0; i < n; ++i) {
                const auto& a = ring[i];
                const auto& b = ring[(i + 1) % n];
                if ((a.y <= py) != (b.y <= py))
                    crossings.emplace_back(a.x + (b.x - a.x) * (py - a.y) / (b.y - a.y), b.y > a.y ? 1 : -1);
            }
            std::sort(crossings.begin(), crossings.end());
            std::size_t next = 0;
            int winding = 0;
            for (int x = x0; x <= x1; ++x) {
                const double px = left + x * cell;
                for (; next < crossings.size() && crossings[next].first <= px; ++next)
                    winding += crossings[next].second;
                const double distance = std::sqrt(nearest[at(x, y)]) * (winding ? 1.0 : -1.0);
                const double t = std::clamp(distance / fade + 0.35, 0.0, 1.0);
                const float strength = static_cast<float>(t * t * (3.0 - 2.0 * t));
                if (strength <= field[at(x, y)]) continue;
                field[at(x, y)] = strength;
                strongest[at(x, y)] = static_cast<std::int32_t>(r);
            }
        }
    }
    constexpr std::uint32_t kUnused = 0xFFFFFFFF;
    struct Corner { std::uint32_t index; std::size_t group; };
    std::vector<Corner> corners(total, Corner{kUnused, 0});
    const auto vertex = [&](int x, int y, std::size_t group) {
        auto& [index, usedBy] = corners[at(x, y)];
        if (index == kUnused || usedBy != group) {
            usedBy = group;
            const auto ring = strongest[at(x, y)];
            const auto& line = rows[static_cast<std::size_t>(y)];
            const double px = left + x * cell;
            index = meshes[group].add(stripes ? Vector2D{(line.y + px) * kHalfRoot, (line.y - px) * kHalfRoot}
                                     : Vector2D{px, line.y}, field[at(x, y)] * line.strength,
                                     ring < 0 ? -1 : rings[static_cast<std::size_t>(ring)].index);
        }
        return index;
    };
    const auto all = [&](int x, int y, const auto& test) {
        return test(field[at(x, y)]) && test(field[at(x + 1, y)]) &&
               test(field[at(x, y + 1)]) && test(field[at(x + 1, y + 1)]);
    };
    const auto empty = [](float v) { return v <= 0.f; };
    const auto full = [](float v) { return v >= 1.f; };
    for (int y = 0; y + 1 < ny; ++y) {
        if (rows[static_cast<std::size_t>(y)].gapBelow) continue;
        for (int x = 0; x + 1 < nx; ++x) {
            if (all(x, y, empty)) continue;
            // The bowl that is strongest here decides which mesh this piece is in.
            std::size_t best = at(x, y);
            for (const auto other : {at(x + 1, y), at(x, y + 1), at(x + 1, y + 1)})
                if (field[other] > field[best]) best = other;
            const auto ring = strongest[best];
            const auto group = rings[static_cast<std::size_t>(ring)].group;
            const auto even = [&](int column) {
                return all(column, y, full) && strongest[at(column, y)] == ring &&
                       strongest[at(column + 1, y)] == ring && strongest[at(column, y + 1)] == ring &&
                       strongest[at(column + 1, y + 1)] == ring;
            };
            int end = x + 1;
            if (even(x)) // one long piece across an evenly tinted row
                while (end + 1 < nx && even(end)) ++end;
            auto& mesh = meshes[group];
            const auto a = vertex(x, y, group), b = vertex(end, y, group);
            const auto c = vertex(end, y + 1, group), d = vertex(x, y + 1, group);
            // Split along the side that changes least, for an even fade.
            if (std::abs(mesh.strength[a] - mesh.strength[c]) <= std::abs(mesh.strength[b] - mesh.strength[d])) {
                mesh.triangle(a, b, c);
                mesh.triangle(a, c, d);
            } else {
                mesh.triangle(a, b, d);
                mesh.triangle(b, c, d);
            }
            x = end - 1;
        }
    }
    return meshes;
}

struct ShadedArea {
    std::array<float, 4> color{};
    AreaMesh mesh;
};
constexpr float kSoftFill = 0.5f, kStripeFill = 0.4f; // opacity per style
std::vector<ShadedArea> g_shadedAreas; // one for each colour
std::vector<std::array<float, 4>> g_bowlColours; // difficulty colours seen on bowls, for the legend
std::uintptr_t g_shadedLayer = 0; // stroke layer they belong to
std::unordered_map<std::int32_t, std::array<float, 4>> g_groundColours; // line colour by bowl
struct GroundView { // what the ground stripes are cut for
    MapCamera camera;
    LabelBox box{};
    double stripes = 0.0;
    std::uint64_t version = 0;
    std::unordered_set<std::int32_t> bowls; // on screen
} g_groundView;

using PaintAreaFn = void(__fastcall*)(std::uintptr_t elementList, std::int32_t layerId,
                                      std::uintptr_t geometry, const MapArea* area, float opacity);
PaintAreaFn g_paintArea = nullptr;
using PaintStrokeLayerFn = std::int32_t(__fastcall*)(std::uintptr_t layer, std::uintptr_t args,
    std::uintptr_t geometry, std::uintptr_t culling, std::uintptr_t elementList,
    std::int32_t layerId, std::uintptr_t style, bool parentEnabled);
PaintStrokeLayerFn g_originalPaintStrokeLayer = nullptr;

// FSlateDrawElement::MakeCustomVerts, which copies the arrays it is given.
using MakeTrianglesFn = std::uintptr_t(__fastcall*)(std::uintptr_t elementList, std::uintptr_t layerId,
    std::uintptr_t resource, std::uintptr_t vertices, std::uintptr_t indices, std::uintptr_t a6,
    std::uintptr_t a7, std::uintptr_t a8, std::uintptr_t a9, std::uintptr_t a10);
MakeTrianglesFn g_originalMakeTriangles = nullptr;

// The mesh that replaces the triangles of the area being painted right now.
struct PendingMesh {
    const MapArea* area;
    const AreaMesh* mesh;
    std::uintptr_t geometry;
    float strength;
    const TrailSet* lit; // highlighted trails, if any are
};
thread_local const PendingMesh* t_pendingMesh = nullptr;
int g_meshLogs = 0;

std::uintptr_t __fastcall hooked_make_triangles(std::uintptr_t elementList, std::uintptr_t layerId,
        std::uintptr_t resource, std::uintptr_t vertices, std::uintptr_t indices, std::uintptr_t a6,
        std::uintptr_t a7, std::uintptr_t a8, std::uintptr_t a9, std::uintptr_t a10) {
    const auto* pending = std::exchange(t_pendingMesh, nullptr);
    const auto original = [&](std::uintptr_t v, std::uintptr_t i) {
        return g_originalMakeTriangles(elementList, layerId, resource, v, i, a6, a7, a8, a9, a10);
    };
    if (const auto* strength = std::exchange(t_areaStrength, nullptr); strength && !pending) {
        // One of the game's areas, partly behind terrain: fade the corners out of sight.
        constexpr std::size_t kBytes = 44, kAlphaAt = 0x23;
        ArrayHeader made{};
        if (read_at(vertices, made) && made.data && made.num == static_cast<std::int32_t>(strength->size())) {
            for (std::int32_t i = 0; i < made.num; ++i) {
                const auto at = made.data + static_cast<std::uintptr_t>(i) * kBytes + kAlphaAt;
                std::uint8_t alpha = 0;
                if (!read_at(at, alpha)) break;
                alpha = static_cast<std::uint8_t>(alpha * (*strength)[static_cast<std::size_t>(i)] + 0.5f);
                safe_copy(reinterpret_cast<void*>(at), &alpha, 1);
            }
        }
        return original(vertices, indices);
    }
    if (!pending) return original(vertices, indices);
    // FSlateVertex: 44 bytes with the position at 0x18 and the colour at 0x20
    // (alpha last). Check that against the vertices the game just made.
    constexpr std::size_t kVertexBytes = 44, kPosition = 0x18, kAlpha = 0x23;
    ArrayHeader made{};
    std::array<std::byte, kVertexBytes> vertex{};
    std::array<float, 6> m{}; // render transform: 2x2 matrix, then translation
    Vector2D first{};
    std::array<float, 2> position{};
    const auto transformed = [&](const Vector2D& p) {
        const float x = static_cast<float>(p.x), y = static_cast<float>(p.y);
        return std::array<float, 2>{x * m[0] + y * m[2] + m[4], x * m[1] + y * m[3] + m[5]};
    };
    bool valid = read_at(vertices, made) && made.num == pending->area->num &&
        read_at(made.data, vertex) && read_at(pending->geometry + 0x1C, m) &&
        read_at(pending->area->points, first);
    if (valid) {
        std::memcpy(position.data(), vertex.data() + kPosition, sizeof(position));
        const auto expected = transformed(first);
        valid = std::abs(expected[0] - position[0]) < 0.5f && std::abs(expected[1] - position[1]) < 0.5f;
    }
    const auto& mesh = *pending->mesh;
    if (g_meshLogs++ < 3)
        write_status("SHADE mesh: layout=" + std::string(valid ? "ok" : "unexpected") +
                     " corners=" + std::to_string(mesh.points.size()) +
                     " triangles=" + std::to_string(mesh.indices.size() / 3));
    if (!valid) return original(vertices, indices);
    if (mesh.indices.empty()) return 0;
    std::vector<std::byte> corners(mesh.points.size() * kVertexBytes);
    constexpr float kFaded = 0.25f; // as the game fades lines that are not highlighted
    for (std::size_t i = 0; i < mesh.points.size(); ++i) {
        const auto at = transformed(mesh.points[i]);
        const float strength = pending->strength *
            (pending->lit && !pending->lit->contains(mesh.owner[i]) ? kFaded : 1.f);
        std::memcpy(vertex.data() + kPosition, at.data(), sizeof(at));
        vertex[kAlpha] = static_cast<std::byte>(static_cast<int>(
            std::clamp(mesh.strength[i] * strength, 0.f, 1.f) * 255.f + 0.5f));
        std::memcpy(corners.data() + i * kVertexBytes, vertex.data(), kVertexBytes);
    }
    const ArrayHeader cornerView{reinterpret_cast<std::uintptr_t>(corners.data()),
                                 static_cast<std::int32_t>(mesh.points.size()),
                                 static_cast<std::int32_t>(mesh.points.size())};
    const ArrayHeader indexView{reinterpret_cast<std::uintptr_t>(mesh.indices.data()),
                                static_cast<std::int32_t>(mesh.indices.size()),
                                static_cast<std::int32_t>(mesh.indices.size())};
    return original(reinterpret_cast<std::uintptr_t>(&cornerView),
                    reinterpret_cast<std::uintptr_t>(&indexView));
}

PaintAreaFn g_originalPaintArea = nullptr;

// Each corner of a park's area is in sight if the nearest point of a park trail is.
// Null if the corners cannot be read.
const AreaInSight* area_in_sight(const MapArea& area) {
    constexpr double kFurthest = 400.0; // further from every park trail, it is left alone
    const auto count = static_cast<std::size_t>(area.num);
    const std::size_t bytes = count * sizeof(Vector2D);
    for (const auto& known : g_areasInSight)
        if (known.corners.size() == count && same_bytes(known.corners.data(), area.points, bytes)) return &known;
    AreaInSight sight{std::vector<Vector2D>(count), std::vector<float>(count, 1.f)};
    if (!safe_copy(sight.corners.data(), reinterpret_cast<const void*>(area.points), bytes)) return nullptr;
    for (std::size_t i = 0; i < count; ++i) {
        double best = kFurthest;
        for (const auto& line : g_parkLines)
            for (std::size_t k = 0; k < line.points.size(); ++k) {
                const double d = distance(line.points[k], sight.corners[i]);
                if (d < best) { best = d; sight.strength[i] = line.visible[k] ? 1.f : 0.f; }
            }
        if (sight.strength[i] == 0.f) ++sight.hidden;
    }
    if (g_areasInSight.size() >= 256) g_areasInSight.clear();
    return &g_areasInSight.emplace_back(std::move(sight));
}

// The game's own areas: left out when all of one is behind terrain, and faded
// where its corners are.
void __fastcall hooked_paint_area(std::uintptr_t elementList, std::int32_t layerId,
                                  std::uintptr_t geometry, const MapArea* area, float opacity) {
    const auto original = [&] { g_originalPaintArea(elementList, layerId, geometry, area, opacity); };
    if (t_pendingMesh || !area || (!hides_covered() && !g_farLimit.on)) return original();
    if (g_parkLines.empty() || area->num < 1 || area->num > 4096) return original();
    const auto* sight = area_in_sight(*area);
    if (!sight || sight->hidden == 0) return original();
    // A park mostly behind terrain goes. Otherwise the corners out of sight fade,
    // and its dashed edge, which the painter draws by itself, fades as a whole.
    const std::size_t count = sight->corners.size();
    if (sight->hidden * 2 >= count) return;
    t_areaStrength = &sight->strength;
    g_originalPaintArea(elementList, layerId, geometry, area,
                        opacity * static_cast<float>(count - sight->hidden) / static_cast<float>(count));
    t_areaStrength = nullptr;
}

// Draw a mesh through the game's area painter, with a placeholder for it to fill.
void paint_mesh(std::uintptr_t elementList, std::int32_t layerId, std::uintptr_t geometry,
                const AreaMesh& mesh, const std::array<float, 4>& color, float strength,
                const TrailSet* lit = nullptr) {
    if (mesh.indices.empty()) return;
    const Vector2D p = mesh.points.front();
    const std::array<Vector2D, 3> placeholder{{p, {p.x + 4.0, p.y}, {p.x, p.y + 4.0}}};
    MapArea area;
    area.points = reinterpret_cast<std::uintptr_t>(placeholder.data());
    area.num = area.max = static_cast<std::int32_t>(placeholder.size());
    area.color = color;
    const PendingMesh pending{&area, &mesh, geometry, strength, lit};
    t_pendingMesh = &pending;
    g_paintArea(elementList, layerId, geometry, &area, 0.f); // no dashed edge
    t_pendingMesh = nullptr;
}

// Project one outline, cutting off anything behind the camera.
std::vector<Vector2D> project_ring(const std::vector<Vector3D>& ring, const MapCamera& camera) {
    constexpr double kNear = 100.0;
    std::vector<Vector2D> result;
    for (std::size_t i = 0; i < ring.size(); ++i) {
        const auto& a = ring[i];
        const auto& b = ring[(i + 1) % ring.size()];
        const double da = camera.depth(a) - kNear, db = camera.depth(b) - kNear;
        if (da >= 0.0) result.push_back(camera.project(a));
        if ((da >= 0.0) != (db >= 0.0)) {
            const double t = da / (da - db);
            result.push_back(camera.project({a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t,
                                             a.z + (b.z - a.z) * t}));
        }
    }
    return result;
}

int g_shadePasses = 0;

// Where one stripe of the hatching is. Stripes keep their width at any zoom,
// so they cannot be tied to the terrain exactly. Instead they are moved along
// with the bowls, mostly those near the middle of the view.
double g_stripePosition = 0.0;
std::unordered_map<std::int32_t, double> g_ringPositions; // across the stripes

void follow_with_stripes(const std::vector<std::pair<std::int32_t, Vector2D>>& centres,
                         const LabelBox& view) {
    const Vector2D middle{(view.left + view.right) / 2, (view.top + view.bottom) / 2};
    double moved = 0.0, weights = 0.0;
    std::unordered_map<std::int32_t, double> positions;
    for (const auto& [index, centre] : centres) {
        const double position = positions[index] = across_stripes(centre);
        const auto before = g_ringPositions.find(index);
        if (before == g_ringPositions.end()) continue;
        const double distance = std::hypot(centre.x - middle.x, centre.y - middle.y) / 300.0;
        const double weight = 1.0 / (1.0 + distance * distance);
        moved += weight * (position - before->second);
        weights += weight;
    }
    if (weights > 0.0 && std::isfinite(moved))
        g_stripePosition = std::fmod(g_stripePosition + moved / weights, kStripePeriod);
    g_ringPositions = std::move(positions);
}

// Work out the areas to fill. `paths` are the bowls' own lines, which say
// where each bowl is on the map and how much of it is hidden by terrain.
void update_shaded_bowls(std::uintptr_t mapWidget, std::uintptr_t layer,
                         const std::vector<StrokePath>& paths) {
    g_shadedAreas.clear();
    g_shadedLayer = layer;
    const bool hatched = g_strokeStyle == StrokeStyle::Hatched;
    const auto fixedColour = static_cast<std::size_t>(g_areaColour);
    const bool byDifficulty = fixedColour >= kAreaColours.size();
    std::vector<SoftRing> softRings;
    std::vector<std::pair<std::int32_t, Vector2D>> centres;
    if (!g_originalPaintStrokeLayer || !g_paintArea || g_bowlRings.empty()) return;
    const auto camera = map_camera(mapWidget);
    const bool log = g_shadePasses++ < 6;
    if (!camera) {
        if (log) write_status("SHADE: camera unavailable");
        return;
    }
    std::unordered_map<std::int32_t, const StrokePath*> pathByIndex;
    for (const auto& path : paths) {
        auto& best = pathByIndex[path.index];
        if (!best || path.points.size() > best->points.size()) best = &path;
    }
    const auto viewport = map_viewport(mapWidget);
    int behind = 0, outside = 0, missing = 0, misplaced = 0;
    for (const auto& ring : g_bowlRings) {
        const auto found = pathByIndex.find(ring.index);
        if (found == pathByIndex.end()) { ++missing; continue; }
        const auto& path = *found->second;
        std::size_t group = 0;
        if (byDifficulty) {
            const std::array<float, 4> colour{path.color[0], path.color[1], path.color[2], 1.f};
            const auto known = std::find(g_bowlColours.begin(), g_bowlColours.end(), colour);
            group = static_cast<std::size_t>(known - g_bowlColours.begin());
            if (known == g_bowlColours.end()) {
                if (group < 16) g_bowlColours.push_back(colour);
                else group = 0;
            }
            if (g_groundShading) g_groundColours[ring.index] = colour;
        }
        const auto seen = std::count_if(path.visible.begin(), path.visible.end(),
                                        [](std::uint8_t v) { return v != 0; });
        if (!g_groundShading && seen * 3 < static_cast<std::ptrdiff_t>(path.visible.size())) { ++behind; continue; }
        auto outline = project_ring(ring.points, *camera);
        if (outline.size() < 3) { ++outside; continue; }
        LabelBox box{1e18, 1e18, -1e18, -1e18};
        for (const auto& p : outline) {
            box = {std::min(box.left, p.x), std::min(box.top, p.y),
                   std::max(box.right, p.x), std::max(box.bottom, p.y)};
        }
        if (!(box.right - box.left < 1e5 && box.bottom - box.top < 1e5) ||
            (viewport && (box.right < viewport->left || box.left > viewport->right ||
                          box.bottom < viewport->top || box.top > viewport->bottom))) {
            ++outside;
            continue;
        }
        // The game's own line has to pass through the area projected here. If it does
        // not, the area is at the wrong place and is left out.
        const auto& check = path.points[path.points.size() / 2];
        constexpr double kTolerance = 12.0;
        if (check.x < box.left - kTolerance || check.x > box.right + kTolerance ||
            check.y < box.top - kTolerance || check.y > box.bottom + kTolerance) {
            ++misplaced;
            continue;
        }
        centres.emplace_back(ring.index, Vector2D{(box.left + box.right) / 2, (box.top + box.bottom) / 2});
        softRings.push_back({std::move(outline), ring.index, group});
    }
    if (g_groundShading) { // laid on the terrain instead
        const LabelBox view = viewport.value_or(LabelBox{0.0, 0.0, 2560.0, 1440.0});
        if (hatched) follow_with_stripes(centres, view);
        auto& held = g_groundView;
        if (!held.version || held.stripes != g_stripePosition ||
            std::memcmp(&held.camera, &*camera, sizeof(MapCamera)) != 0 ||
            std::memcmp(&held.box, &view, sizeof(view)) != 0) ++held.version;
        held.camera = *camera;
        held.box = view;
        held.stripes = g_stripePosition;
        held.bowls.clear();
        for (const auto& [index, centre] : centres) held.bowls.insert(index);
        return;
    }
    const std::size_t shown = softRings.size();
    if (!softRings.empty()) {
        const LabelBox view = viewport.value_or(LabelBox{0.0, 0.0, 2560.0, 1440.0});
        if (hatched) follow_with_stripes(centres, view);
        auto meshes = fill_soft(std::move(softRings), byDifficulty ? g_bowlColours.size() : 1, view,
                                hatched ? std::optional<double>(g_stripePosition) : std::nullopt);
        for (std::size_t i = 0; i < meshes.size(); ++i)
            g_shadedAreas.push_back({byDifficulty ? g_bowlColours[i] : kAreaColours[fixedColour],
                                     std::move(meshes[i])});
    }
    if (log)
        write_status("SHADE: outlines=" + std::to_string(g_bowlRings.size()) +
                     " shown=" + std::to_string(shown) +
                     " behind_terrain=" + std::to_string(behind) +
                     " off_screen=" + std::to_string(outside) +
                     " no_line=" + std::to_string(missing) +
                     " misplaced=" + std::to_string(misplaced) +
                     " centre=" + std::to_string(static_cast<int>(camera->centre.x)) + "," +
                     std::to_string(static_cast<int>(camera->centre.y)) +
                     " scale=" + std::to_string(static_cast<int>(camera->scale.x)) + "," +
                     std::to_string(static_cast<int>(camera->scale.y)));
}

// --- Legend -------------------------------------------------------------------
// Rows for this mod's own map symbols, made with the game's own row functions so
// that they look like the rest. Each sample is an empty stroke layer widget,
// which hooked_paint_stroke_layer then draws on.
enum class LegendSample { Ungroomed, Night, Bowl };
std::unordered_map<std::uintptr_t, LegendSample> g_legendSamples; // by sample widget
int g_legendPasses = 0;

using BuildLegendFn = void(__fastcall*)(std::uintptr_t mapWidget);
BuildLegendFn g_originalBuildLegend = nullptr;
using AddLegendRowFn = void(__fastcall*)(std::uintptr_t mapWidget, std::uintptr_t sample,
                                         const RC::Unreal::FText* label, std::uint8_t kind,
                                         std::uint8_t difficulty);
AddLegendRowFn g_addLegendRow = nullptr;
using MakeLegendSampleFn = std::uintptr_t(__fastcall*)(std::uintptr_t mapWidget, void* stroke,
                                                       void* areas);
MakeLegendSampleFn g_makeLegendSample = nullptr;
constexpr std::size_t kLegendRowCountOffset = 0x508, kHoveredLegendRowOffset = 0x510;
constexpr std::size_t kLegendSourceOffset = 0x578; // weak pointer to the trail records
// What the game's legend rows are for; 1 is the lifts.
constexpr std::uint8_t kDifficultyRow = 0;
constexpr std::uint8_t kClosedRow = 2, kTerrainParkRow = 3, kBusyRow = 4, kVeryBusyRow = 5;
std::unordered_map<std::int32_t, LegendSample> g_legendRows; // by position in the game's list

using HighlightLegendFn = void(__fastcall*)(std::uintptr_t mapWidget);
HighlightLegendFn g_originalHighlightLegend = nullptr;
using ResolveWeakObjectFn = std::uintptr_t(__fastcall*)(std::uintptr_t weakPointer);
ResolveWeakObjectFn g_resolveWeakObject = nullptr; // the game's own; null if the object is gone
constexpr double kSampleWidth = 36.0, kSampleHeight = 14.0; // set by the game's row function

constexpr std::size_t kTargetKindOffset = 0x568; // what the mouse is on: kind, then index
bool g_hubTargetReadable = false;

void update_legend_totals(std::uintptr_t mapWidget);
bool highlight_way_down(std::uintptr_t mapWidget);
void order_legend_rows(std::uintptr_t mapWidget, std::int32_t gameRows, const std::vector<LegendSample>& own);
void forget_hidden_rows();

void __fastcall hooked_build_legend(std::uintptr_t mapWidget) {
    reload_visual_settings_if_changed();
    g_legendSamples.clear();
    g_legendRows.clear();
    g_bowlColours.clear();
    forget_hidden_rows();
    g_originalBuildLegend(mapWidget);
    update_legend_totals(mapWidget);
    std::vector<std::pair<LegendSample, const wchar_t*>> rows;
    if (g_ungroomedStyle == 1 && g_originalPaintSymbol)
        rows.emplace_back(LegendSample::Ungroomed, STR("Ungroomed"));
    if (g_nightStyle == 1) rows.emplace_back(LegendSample::Night, STR("Night skiing"));
    if (shades_bowls(g_strokeStyle)) rows.emplace_back(LegendSample::Bowl, STR("Bowl"));
    std::int32_t before = 0;
    // The game leaves the list empty if there is no legend to fill.
    if (!read_at(mapWidget + kLegendRowCountOffset, before) || before <= 0 || before > 64) return;
    int added = 0;
    std::vector<LegendSample> own;
    for (const auto& [kind, name] : rows) {
        std::array<std::byte, 72> stroke{}; // no points: the game adds no line
        ArrayHeader areas{};
        const auto sample = g_makeLegendSample(mapWidget, stroke.data(), &areas);
        if (!sample) break;
        const RC::Unreal::FText label(name);
        g_addLegendRow(mapWidget, sample, &label, kTerrainParkRow, 0);
        g_legendSamples[sample] = kind;
        own.push_back(kind);
        std::int32_t now = 0;
        if (!read_at(mapWidget + kLegendRowCountOffset, now) || now != before + added + 1) break;
        if (g_originalHighlightLegend) {
            g_legendRows[before + added++] = kind;
            continue;
        }
        // Without the highlight hook the mouse would pick out terrain parks here, so this
        // takes the row off the game's list, which is only for that.
        safe_copy(reinterpret_cast<void*>(mapWidget + kLegendRowCountOffset), &before, sizeof(before));
    }
    order_legend_rows(mapWidget, before, own);
    if (g_legendPasses++ < 4)
        write_status("LEGEND: game_rows=" + std::to_string(before) +
                     " added=" + std::to_string(added) + "/" + std::to_string(rows.size()));
}

bool legend_row_covers(LegendSample kind, std::int32_t index) {
    if (kind == LegendSample::Bowl) return index_is_replaced_bowl(index);
    const auto* facts = trail_facts(index);
    if (!facts || !facts->trail || !facts->known) return false;
    return kind == LegendSample::Night ? facts->night
                                       : !facts->groomed && !index_is_replaced_bowl(index);
}

// The game picks the trails to highlight for the legend row under the mouse. For a terrain
// park row it takes every record that says it is one. This mod's rows are of that kind, and
// while the game looks through the records, those numbers say which trails the row stands
// for. They are put back at once.
void highlight_records(std::uintptr_t mapWidget, const std::function<bool(std::int32_t)>& covers) {
    const ArrayHeader records = source_records(g_resolveWeakObject(mapWidget + kLegendSourceOffset));
    std::vector<std::int32_t> saved;
    for (std::int32_t i = 0; i < records.num; ++i) {
        const auto number = source_record(records, i) + kSourceRecordParkOffset;
        const std::int32_t covered = covers(i) ? 1 : 0;
        std::int32_t before = 0;
        if (!read_at(number, before) || !safe_copy(reinterpret_cast<void*>(number), &covered, sizeof(covered))) break;
        saved.push_back(before);
    }
    g_originalHighlightLegend(mapWidget);
    for (std::int32_t i = 0; i < std::ssize(saved); ++i)
        safe_copy(reinterpret_cast<void*>(source_record(records, i) + kSourceRecordParkOffset),
                  &saved[static_cast<std::size_t>(i)], sizeof(std::int32_t));
}

void __fastcall hooked_highlight_legend(std::uintptr_t mapWidget) {
    g_wayDown = {};
    std::int32_t hovered = -1;
    const auto row = read_at(mapWidget + kHoveredLegendRowOffset, hovered)
        ? g_legendRows.find(hovered) : g_legendRows.end();
    if (row != g_legendRows.end())
        highlight_records(mapWidget, [&](std::int32_t i) { return legend_row_covers(row->second, i); });
    else if (highlight_way_down(mapWidget))
        return;
    else
        g_originalHighlightLegend(mapWidget);
    g_wayTurn = {};
}

// A small piece of shaded bowl: one soft patch, or a few stripes. With several
// `parts`, only the stripes or the section for number `part`.
AreaMesh sample_bowl_mesh(bool hatched, int part, int parts) {
    constexpr double kFade = 3.0, kStripe = 5.0, kSpacing = 12.0;
    const double from = kSampleWidth * part / parts, to = kSampleWidth * (part + 1) / parts;
    AreaMesh mesh;
    const auto corner = [&](double x, double y) {
        const double edge = std::min({x, kSampleWidth - x, y, kSampleHeight - y});
        return mesh.add({x, y}, static_cast<float>(std::clamp(edge / kFade, 0.0, 1.0)));
    };
    // One-pixel rows, with corners where the fade starts and ends.
    const auto band = [&](double y, double top0, double top1, double low0, double low1) {
        const auto inside = [](double x) { return std::clamp(x, 0.0, kSampleWidth); };
        const auto a = corner(inside(top0), y), b = corner(inside(top1), y);
        const auto c = corner(inside(low0), y + 1.0), d = corner(inside(low1), y + 1.0);
        mesh.triangle(a, b, c);
        mesh.triangle(b, d, c);
    };
    for (double y = 0.0; y < kSampleHeight; y += 1.0) {
        if (hatched) {
            for (int i = part; i < 4; i += parts) {
                const double x = 5.0 + i * kSpacing - y;
                for (const double left : {x, x + kStripe / 2})
                    band(y, left, left + kStripe / 2, left - 1.0, left + kStripe / 2 - 1.0);
            }
        } else {
            const double edges[] = {from, std::clamp(kFade, from, to),
                                    std::clamp(kSampleWidth - kFade, from, to), to};
            for (int i = 0; i < 3; ++i) band(y, edges[i], edges[i + 1], edges[i], edges[i + 1]);
        }
    }
    return mesh;
}

void paint_legend_sample(LegendSample kind, std::uintptr_t geometry, std::uintptr_t elementList,
                         std::int32_t layerId, float opacity) {
    const std::array<Vector2D, 2> line{{{3.0, kSampleHeight / 2}, {kSampleWidth - 3.0, kSampleHeight / 2}}};
    constexpr float kThickness = 4.0f;
    if (kind == LegendSample::Ungroomed) {
        if (!g_originalPaintSymbol) return;
        LineParts dots;
        add_dots(line, kThickness, dots);
        paint_dots(elementList, static_cast<std::uintptr_t>(layerId + 2), geometry, dots.points,
                   g_darkColor.data(), kThickness, opacity);
        return;
    }
    if (kind == LegendSample::Night) {
        const ArrayHeader view{reinterpret_cast<std::uintptr_t>(line.data()), 2, 2};
        const auto paint = [&](int layer, const float* color, float width, float alpha) {
            g_originalPaintLine(elementList, static_cast<std::uintptr_t>(layerId + layer), geometry,
                reinterpret_cast<std::uintptr_t>(&view), reinterpret_cast<std::uintptr_t>(color),
                width, alpha, 0);
        };
        // Stronger than on the map, because the legend is nearly as light as the glow.
        paint(1, kLampColour, kThickness + 8.0f, opacity * 0.5f);
        paint(1, kLampColour, kThickness + 4.0f, opacity * 0.8f);
        paint(2, g_darkColor.data(), kThickness, opacity);
        return;
    }
    const StrokeStyle style = g_strokeStyle;
    if (!shades_bowls(style) || !g_paintArea) return;
    // On a patch of snow, as light colours would not show on the legend itself.
    static constexpr std::array<float, 4> kSnow{0.565f, 0.638f, 0.745f, 1.f}; // #C6D1E0
    AreaMesh patch;
    const auto a = patch.add({0.0, 0.0}, 1.f), b = patch.add({kSampleWidth, 0.0}, 1.f);
    const auto c = patch.add({kSampleWidth, kSampleHeight}, 1.f), d = patch.add({0.0, kSampleHeight}, 1.f);
    patch.triangle(a, b, c);
    patch.triangle(a, c, d);
    paint_mesh(elementList, layerId, geometry, patch, kSnow, opacity);
    std::vector<std::array<float, 4>> colours;
    const auto fixedColour = static_cast<std::size_t>(g_areaColour);
    if (fixedColour < kAreaColours.size()) colours.push_back(kAreaColours[fixedColour]);
    else colours.assign(g_bowlColours.begin(),
                        g_bowlColours.begin() + std::min<std::ptrdiff_t>(4, std::ssize(g_bowlColours)));
    const bool hatched = style == StrokeStyle::Hatched;
    // Stronger than on the map: pale stripes this small would not show.
    constexpr float kSampleStripe = 0.85f;
    const int parts = static_cast<int>(colours.size());
    for (int i = 0; i < parts; ++i)
        paint_mesh(elementList, layerId + 1, geometry, sample_bowl_mesh(hatched, i, parts),
                   colours[static_cast<std::size_t>(i)], opacity * (hatched ? kSampleStripe : kSoftFill));
}

// The painter draws the parts of a line behind terrain faintly, but the arrows and
// end bars on them at full strength. This works out what a map layer shows instead:
// only the parts in sight, each as a line of its own.
// Short covered stretches stay faint, so that a small bump does not break a line.
// Longer ones are left out, and the line fades quickly where it goes out of sight.
class ShownLines {
public:
    // Returns false if the layer shows its lines as they are. Without a change since the
    // last time, the result stays the same.
    bool update(std::uintptr_t layer) {
        const bool way = g_wayDown.active && layer == g_wayDown.layer;
        State now;
        now.covered = hides_covered();
        if ((!now.covered && !way && !g_farLimit.on) || !read_stroke_list(layer, now.strokes)) return false;
        const auto count = static_cast<std::size_t>(now.strokes.num);
        const std::size_t bytes = count * sizeof(Record);
        const bool map = layer == g_mapLines.layer && now.strokes == g_mapLines.strokes;
        const bool faces = map && g_lineFacing.size() == count;
        now.lines = map ? g_mapLines.version : 0;
        now.way = way ? g_wayDown.version : 0;
        if (faces) now.lit = highlighted_trails(layer);
        if (map && now == m_state && m_source.size() == count &&
            same_bytes(m_source.data(), now.strokes.data, bytes)) return m_changed;

        m_changed = false;
        m_source.resize(count);
        if (!safe_copy(m_source.data(), reinterpret_cast<const void*>(now.strokes.data), bytes)) {
            m_source.clear();
            return false;
        }
        m_state = now;
        m_records.clear();
        m_looks.clear();
        m_firsts.clear();
        m_points.clear();
        m_flags.clear();
        StrokePath other; // a line of another layer
        for (std::size_t i = 0; i < count; ++i) {
            const Record& record = m_source[i];
            if (!map) read_stroke_path(now.strokes.data + i * sizeof(Record), other);
            const StrokePath& path = map ? g_mapLines.lines[i] : other;
            if (!path.points.empty() &&
                ((way && add_way_down(record, path)) ||
                 (faces && add_facing(record, path, g_lineFacing[i])) ||
                 (now.covered && add_parts(record, path.points, path.visible)))) {
                m_changed = true;
                continue;
            }
            m_records.push_back(record);
            m_looks.push_back({});
            m_firsts.push_back(kGamesOwn);
        }
        for (std::size_t i = 0; i < m_records.size(); ++i) {
            if (m_firsts[i] == kGamesOwn) continue;
            const auto points = reinterpret_cast<std::uintptr_t>(m_points.data() + m_firsts[i]);
            const auto flags = reinterpret_cast<std::uintptr_t>(m_flags.data() + m_firsts[i]);
            std::memcpy(m_records[i].data(), &points, sizeof(points));
            std::memcpy(m_records[i].data() + 0x10, &flags, sizeof(flags));
        }
        return m_changed;
    }

    ArrayHeader list() const {
        const auto size = static_cast<std::int32_t>(m_records.size());
        return {size ? reinterpret_cast<std::uintptr_t>(m_records.data()) : 0, size, size};
    }

    // How to paint the record that a colour belongs to.
    PartLook look(std::uintptr_t colorPtr) const {
        const auto data = reinterpret_cast<std::uintptr_t>(m_records.data());
        if (colorPtr < data + 0x20) return {};
        const auto index = (colorPtr - 0x20 - data) / sizeof(Record);
        return index < m_looks.size() ? m_looks[index] : PartLook{};
    }

private:
    using Record = std::array<std::byte, kStrokeBytes>;
    using Visible = std::span<const std::uint8_t>;
    static constexpr std::size_t kStartBar = 0x34, kEndBar = 0x35, kGamesOwn = ~std::size_t{0};

    static bool out_of_sight(std::uint8_t visible) { return visible == 0; }

    static Record without_bars(Record record, bool start, bool end) {
        if (start) record[kStartBar] = std::byte{0};
        if (end) record[kEndBar] = std::byte{0};
        return record;
    }

    // Adds a line. Without `visible`, all of it is in sight.
    void add(const Record& record, PathView points, Visible visible, PartLook look) {
        if (points.size() < 2) return;
        const auto size = static_cast<std::int32_t>(points.size());
        const ArrayHeader list{0, size, size}; // the address is filled in at the end
        Record& part = m_records.emplace_back(record);
        std::memcpy(part.data(), &list, sizeof(list));
        std::memcpy(part.data() + 0x10, &list, sizeof(list));
        if (look.edge) // no dashes, arrows or symbols on these few pixels
            for (const std::size_t offset : {0x3C, 0x3D, 0x3E, 0x3F}) part[offset] = std::byte{0};
        look.strength *= m_strength;
        m_looks.push_back(look);
        m_firsts.push_back(m_points.size());
        m_points.insert(m_points.end(), points.begin(), points.end());
        if (visible.empty()) m_flags.resize(m_points.size(), 1);
        else m_flags.insert(m_flags.end(), visible.begin(), visible.end());
    }

    void add_piece(const Record& record, PathView points, Visible visible, float strength) {
        m_strength = strength;
        if (!m_state.covered || !add_parts(record, points, visible)) add(record, points, visible, {});
        m_strength = 1.f;
    }

    // The game highlights whole trails. Fade the parts that the way down leaves out.
    // Returns false if it takes in the whole line.
    bool add_way_down(const Record& record, const StrokePath& path) {
        constexpr float kFaded = 0.25f; // as the game fades other lines
        const auto found = g_wayDown.parts.find(path.index);
        if (found == g_wayDown.parts.end()) return false;
        const std::size_t last = path.points.size() - 1;
        std::vector<std::uint8_t> lit(last);
        for (std::size_t i = 0; i < last; ++i) {
            const Vector2D a = path.points[i], b = path.points[i + 1];
            lit[i] = found->second.covers({(a.x + b.x) / 2, (a.y + b.y) / 2});
        }
        if (std::all_of(lit.begin(), lit.end(), [](auto v) { return v != 0; })) return false;
        for (std::size_t from = 0, to = 0; from < last; from = to) {
            while (to < last && lit[to] == lit[from]) ++to;
            add_piece(without_bars(record, from > 0, to < last),
                      PathView(path.points).subspan(from, to - from + 1),
                      Visible(path.visible).subspan(from, to - from + 1), lit[from] ? 1.f : kFaded);
        }
        return true;
    }

    // Each stretch of the same step is a line of its own. A highlighted trail only
    // fades at the slider's limit. Returns false if the line does not fade.
    bool add_facing(const Record& record, const StrokePath& path, const LineFacing& line) {
        if (line.index != path.index || line.points.empty()) return false;
        const bool lit = m_state.lit && m_state.lit->contains(path.index);
        const auto step = [&](std::size_t i) {
            return lit ? line.steps[i] / kFacingCodes * kFacingCodes : static_cast<int>(line.steps[i]);
        };
        const std::size_t last = line.points.size() - 1;
        for (std::size_t from = 0, to = 1; from < last; from = to, to = from + 1) {
            while (to < last && step(to) == step(from)) ++to;
            const int facing = step(from) % kFacingCodes, limit = step(from) / kFacingCodes;
            if (limit >= kLimitSteps) continue;
            m_path.clear();
            m_visible.clear();
            for (std::size_t i = from; i <= to; ++i) {
                if (line.inserted[i] && i != from && i != to) continue;
                m_path.push_back(line.points[i]);
                m_visible.push_back(line.visible[i]);
            }
            add_piece(without_bars(record, from > 0, to < last), m_path, m_visible,
                      (1.f - (1.f - kFacingFaintest) * facing / kFacingSteps) *
                      (1.f - static_cast<float>(limit) / kLimitSteps));
        }
        return true;
    }

    // Splits a line that is partly behind terrain. Returns false if all of it is in sight.
    bool add_parts(const Record& record, PathView points, Visible visible) {
        constexpr double kShort = 130.0, kLong = 170.0; // covered length: all faint, all hidden
        constexpr double kEdge = 18.0;                  // length of the fade at a ridge
        constexpr int kEdgeSteps = 6;
        if (std::none_of(visible.begin(), visible.end(), out_of_sight)) return false;
        // Nothing in sight: leave out the whole line, however short.
        if (std::all_of(visible.begin(), visible.end(), out_of_sight)) return true;
        const std::size_t count = points.size();
        distances_along(points, m_along);
        const auto& along = m_along;
        const Record inner = without_bars(record, true, true);
        const auto add_between = [&](double from, double to, PartLook look) {
            const auto at = [&](double s) -> Vector2D {
                const auto next = std::clamp<std::size_t>(static_cast<std::size_t>(
                    std::upper_bound(along.begin(), along.end(), s) - along.begin()), 1, count - 1);
                const double step = along[next] - along[next - 1];
                const double t = step > 1e-9 ? std::clamp((s - along[next - 1]) / step, 0.0, 1.0) : 0.0;
                return {points[next - 1].x + (points[next].x - points[next - 1].x) * t,
                        points[next - 1].y + (points[next].y - points[next - 1].y) * t};
            };
            m_edge.assign(1, at(from));
            for (std::size_t i = 0; i < count; ++i)
                if (along[i] > from + 1e-6 && along[i] < to - 1e-6) m_edge.push_back(points[i]);
            m_edge.push_back(at(to));
            add(inner, m_edge, {}, look);
        };
        // Fade from the edge of what is in sight, `direction` along the line.
        const auto fade = [&](double edge, double direction, double room) {
            const double step = std::min(kEdge, room) / kEdgeSteps;
            if (!(step > 0.1)) return;
            for (int k = 0; k < kEdgeSteps; ++k) {
                const double a = edge + direction * step * k, b = a + direction * step;
                add_between(std::min(a, b), std::max(a, b), {1.f - (k + 0.5f) / kEdgeSteps, true});
            }
        };
        const auto add_seen = [&](std::size_t first, std::size_t last) { // both included
            add(without_bars(record, first > 0 || !visible.front(), last + 1 < count || !visible.back()),
                points.subspan(first, last - first + 1), visible.subspan(first, last - first + 1), {});
        };
        std::size_t partStart = 0;
        for (std::size_t i = 0; i < count;) {
            if (visible[i]) { ++i; continue; }
            std::size_t end = i;
            while (end < count && !visible[end]) ++end;
            // From the last point in sight before this stretch to the first after it.
            const bool before = i > 0, after = end < count;
            const std::size_t from = before ? i - 1 : 0, to = after ? end : count - 1;
            const double length = along[to] - along[from];
            if (length > kShort) {
                const float faint = static_cast<float>(std::clamp((kLong - length) / (kLong - kShort), 0.0, 1.0));
                if (before) add_seen(partStart, from);
                if (faint > 0.f) { // nearly short: between faint and hidden
                    m_covered.assign(to - from + 1, 0);
                    add(inner, points.subspan(from, to - from + 1), m_covered, {faint, false});
                } else {
                    // No fade from a single point: there is no line to fade.
                    if (before && from > partStart) fade(along[from], 1.0, after ? length / 2 : length);
                    if (after && to + 1 < count && visible[to + 1]) fade(along[to], -1.0, before ? length / 2 : length);
                }
                partStart = to;
            }
            i = end;
        }
        // The last part, unless the line ended in a stretch that was cut off.
        if (partStart + 1 < count) add_seen(partStart, count - 1);
        return true;
    }

    struct State { // what the result depends on, besides the records
        ArrayHeader strokes{};
        std::uint64_t lines = 0, way = 0; // versions
        bool covered = false;
        std::optional<TrailSet> lit;
        bool operator==(const State&) const = default;
    } m_state;
    std::vector<Record> m_source; // the layer's own records
    bool m_changed = false;
    // The records to show, each with a look and the place of its first point in m_points
    // and m_flags, or kGamesOwn if it still has the game's points.
    std::vector<Record> m_records;
    std::vector<PartLook> m_looks;
    std::vector<std::size_t> m_firsts;
    std::vector<Vector2D> m_points;
    std::vector<std::uint8_t> m_flags;
    float m_strength = 1.f; // of the parts being added
    // Room to work in.
    std::vector<Vector2D> m_path, m_edge;
    std::vector<std::uint8_t> m_visible, m_covered;
    std::vector<double> m_along;
};

// While this exists, a map layer holds the lines to show. The game's own are not changed.
class LinesInSight {
public:
    explicit LinesInSight(std::uintptr_t layer) {
        static ShownLines mapLines; // kept, as they often stay the same for many frames
        ShownLines& lines = layer == g_mapStrokeLayer ? mapLines : m_own;
        const auto address = layer + kLayerStrokesOffset;
        if (!lines.update(layer) || !read_at(address, m_original)) return;
        const ArrayHeader shown = lines.list();
        std::memcpy(reinterpret_cast<void*>(address), &shown, sizeof(shown));
        m_address = address;
        m_outer = std::exchange(g_shownLines, &lines);
    }
    ~LinesInSight() {
        if (!m_address) return;
        g_shownLines = m_outer;
        std::memcpy(reinterpret_cast<void*>(m_address), &m_original, sizeof(m_original));
    }
    LinesInSight(const LinesInSight&) = delete;
    LinesInSight& operator=(const LinesInSight&) = delete;

private:
    std::uintptr_t m_address = 0;
    ArrayHeader m_original{};
    ShownLines m_own;
    const ShownLines* m_outer = nullptr;
};

PartLook part_look(std::uintptr_t colorPtr) {
    return g_shownLines ? g_shownLines->look(colorPtr) : PartLook{};
}

// The Painted look's sky: pale at the horizon, deepening to blue overhead, as on
// printed piste maps. The game's sky dome has no colours to change, so the sky
// is painted on the map like the bowls, from the top of the view down to the
// skyline of the terrain. Worked out by update_painted_sky.
struct PaintedSky {
    bool on = false;
    std::uintptr_t layer = 0;     // the stroke layer it is painted with
    AreaMesh pale, deep;          // pale everywhere, then deep blue fading in upwards
    MapCamera camera;             // the view it was made for
    LabelBox view{};
    int logs = 0;
} g_paintedSky;
constexpr std::array<float, 4> kSkyPale{0.624f, 0.716f, 0.753f, 1.f}; // #CFDCE1, as the haze shows
constexpr std::array<float, 4> kSkyDeep{0.069f, 0.275f, 0.658f, 1.f}; // #4A8FD4

// The small triangles on peaks: 2-D positions that the painter draws after the lines.
// While this exists, the map layer only holds those before the slider's limit.
std::vector<Vector2D> g_shownPeaks;
std::int32_t g_peaksInstalled = -1; // how many there are in all; -1 = leave them alone
constexpr std::uintptr_t kLayerPeaksOffset = 0x348;
class PeaksInReach {
public:
    explicit PeaksInReach(std::uintptr_t layer) {
        if (!g_farLimit.on || !layer || layer != g_mapLines.layer || g_peaksInstalled < 1 ||
            !read_at(layer + kLayerPeaksOffset, m_original) || m_original.num != g_peaksInstalled) return;
        m_address = layer + kLayerPeaksOffset;
        const auto size = static_cast<std::int32_t>(g_shownPeaks.size());
        const ArrayHeader mine{size ? reinterpret_cast<std::uintptr_t>(g_shownPeaks.data()) : 0, size, size};
        std::memcpy(reinterpret_cast<void*>(m_address), &mine, sizeof(mine));
    }
    ~PeaksInReach() {
        if (m_address) std::memcpy(reinterpret_cast<void*>(m_address), &m_original, sizeof(m_original));
    }
    PeaksInReach(const PeaksInReach&) = delete;
    PeaksInReach& operator=(const PeaksInReach&) = delete;
private:
    std::uintptr_t m_address = 0;
    ArrayHeader m_original{};
};

std::int32_t __fastcall hooked_paint_stroke_layer(std::uintptr_t layer, std::uintptr_t args,
        std::uintptr_t geometry, std::uintptr_t culling, std::uintptr_t elementList,
        std::int32_t layerId, std::uintptr_t style, bool parentEnabled) {
    if (layer == g_mapStrokeLayer) g_nextCutLine = 0;
    float opacity = 1.f; // the widget alpha the game applies to its own lines
    if (layer && layer == g_paintedSky.layer && g_paintedSky.on && read_at(style + 0xC, opacity)) {
        paint_mesh(elementList, layerId, geometry, g_paintedSky.pale, kSkyPale, opacity);
        paint_mesh(elementList, layerId, geometry, g_paintedSky.deep, kSkyDeep, opacity);
    }
    if (layer && layer == g_shadedLayer && shades_bowls(g_strokeStyle) && !g_groundShading &&
        !g_shadedAreas.empty() && read_at(style + 0xC, opacity)) {
        const float fill = g_strokeStyle == StrokeStyle::Hatched ? kStripeFill : kSoftFill;
        const auto lit = highlighted_trails(layer);
        for (const auto& shaded : g_shadedAreas)
            paint_mesh(elementList, layerId, geometry, shaded.mesh, shaded.color, opacity * fill,
                       lit ? &*lit : nullptr);
    } else if (const auto sample = g_legendSamples.find(layer);
               sample != g_legendSamples.end() && read_at(style + 0xC, opacity)) {
        paint_legend_sample(sample->second, geometry, elementList, layerId, opacity);
    }
    const LinesInSight lines(layer);
    const PeaksInReach peaks(layer);
    return g_originalPaintStrokeLayer(layer, args, geometry, culling, elementList, layerId,
                                      style, parentEnabled);
}

// --- Trail register -----------------------------------------------------------
// The map's records do not say how a trail is run. Each one is matched to the game's trail
// register by name and, for repeated names, by where the trail starts.
struct RegisteredTrail {
    std::int32_t id = -1;
    Vector3D start{};
    bool groomed = false, night = false;
    float length = 0.f;
};

// One of the game's subsystems for the world that the map is of; 0 if there is none.
std::uintptr_t world_subsystem(std::uintptr_t mapWidget, RC::Unreal::UClass* type) {
    WorldSubsystemParams params{reinterpret_cast<RC::Unreal::UObject*>(mapWidget), type, nullptr};
    if (type) g_world.subsystemLibrary->ProcessEvent(g_world.getSubsystem, &params);
    return reinterpret_cast<std::uintptr_t>(params.result);
}

std::unordered_map<std::wstring, std::vector<RegisteredTrail>> read_trail_register(
        std::uintptr_t mapWidget) {
    std::unordered_map<std::wstring, std::vector<RegisteredTrail>> result;
    const auto subsystem = g_world.trailsReady ? world_subsystem(mapWidget, g_world.trailMapClass) : 0;
    if (!subsystem) return result;
    // TMap<int32, FTrailInfo>: sparse array data, then the allocation bits
    // (four inline words, or a heap pointer once there are more).
    const auto map = subsystem + g_world.trails;
    ArrayHeader slots{};
    std::array<std::uint32_t, 4> inlineBits{};
    std::uintptr_t heapBits = 0;
    std::int32_t bitCount = 0;
    if (!read_at(map, slots) || !read_at(map + 0x10, inlineBits) || !read_at(map + 0x20, heapBits) ||
        !read_at(map + 0x28, bitCount) || slots.num < 1 || slots.num > 8192 ||
        slots.max < slots.num || bitCount < slots.num || !slots.data) return result;
    const std::size_t stride = 8 + g_world.trailSize + 8; // key, value, hash links
    for (std::int32_t i = 0; i < slots.num; ++i) {
        std::uint32_t word = 0;
        if (heapBits) {
            if (!read_at(heapBits + static_cast<std::uintptr_t>(i / 32) * 4, word)) return {};
        } else if (i < 128) {
            word = inlineBits[static_cast<std::size_t>(i) / 32];
        } else {
            return {};
        }
        if (!(word & (1u << (i % 32)))) continue;
        const auto slot = slots.data + static_cast<std::uintptr_t>(i) * stride;
        const auto info = slot + 8;
        std::int32_t key = -1, id = -2;
        RegisteredTrail trail;
        std::uint8_t groomed = 0, night = 0;
        // FTrailInfo starts with its own ID; without that the layout is another one.
        if (!read_at(slot, key) || !read_at(info, id) || key != id ||
            !read_at(info + g_world.curveStart, trail.start) ||
            !read_at(info + g_world.groomed, groomed) || !read_at(info + g_world.night, night) ||
            groomed > 1 || night > 1) return {};
        trail.id = id;
        trail.groomed = groomed != 0;
        trail.night = night != 0;
        if (g_world.length && (!read_at(info + g_world.length, trail.length) ||
                               !std::isfinite(trail.length))) trail.length = 0.f;
        if (const auto name = plain_name(text_at(info + g_world.name)); !name.empty())
            result[name].push_back(trail);
    }
    return result;
}

int g_factPasses = 0;

std::vector<Vector3D> slice_centerline(const std::vector<Vector3D>& ring);

double line_length(const std::vector<Vector3D>& line) {
    double length = 0.0;
    for (std::size_t i = 1; i < line.size(); ++i)
        length += std::hypot(line[i].x - line[i - 1].x, line[i].y - line[i - 1].y,
                             line[i].z - line[i - 1].z);
    return length;
}

void refresh_trail_facts(std::uintptr_t mapWidget, std::uintptr_t sourceContext) {
    g_trailFacts.clear();
    const ArrayHeader source = source_records(sourceContext);
    if (!mapWidget || !source.num) return;
    const auto registered = read_trail_register(mapWidget);
    int trails = 0, matched = 0, ungroomed = 0, night = 0, uphill = 0;
    std::vector<TrailFacts> facts(static_cast<std::size_t>(source.num));
    for (int i = 0; i < source.num; ++i) {
        const auto record = source_record(source, i);
        auto& fact = facts[static_cast<std::size_t>(i)];
        std::uint8_t shape = 0xFF, ring = 0;
        if (!read_at(record, shape) || shape != 0 || !read_at(record + kSourceRecordRingOffset, ring)) continue;
        const auto line = record_points(record);
        if (line.size() < 2) continue;
        const Vector3D& first = line.front();
        ++trails;
        fact.trail = true;
        fact.uphill = !ring && line.back().z > first.z; // the line down a bowl always runs downhill
        if (fact.uphill) ++uphill;
        read_at(record + kSourceRecordDifficultyOffset, fact.difficulty);
        fact.length = line_length(ring ? slice_centerline(line) : line);
        const auto found = registered.find(plain_name(text_at(record + kSourceRecordNameOffset)));
        if (found == registered.end()) continue;
        const RegisteredTrail* best = nullptr;
        double bestDistance = std::numeric_limits<double>::infinity();
        for (const auto& candidate : found->second) {
            const double distance = std::hypot(candidate.start.x - first.x, candidate.start.y - first.y);
            if (!best || distance < bestDistance) { best = &candidate; bestDistance = distance; }
        }
        fact.known = true;
        fact.id = best->id;
        fact.groomed = best->groomed;
        fact.night = best->night;
        if (!ring && best->length > 0.f) fact.length = best->length;
        ++matched;
        if (!fact.groomed) ++ungroomed;
        if (fact.night) ++night;
    }
    g_trailFacts = std::move(facts);
    if (g_factPasses++ < 6)
        write_status("TRAILS: registered_names=" + std::to_string(registered.size()) +
                     " on_map=" + std::to_string(trails) + " matched=" + std::to_string(matched) +
                     " ungroomed=" + std::to_string(ungroomed) + " night=" + std::to_string(night) +
                     " stored_uphill=" + std::to_string(uphill));
}

// --- Map information ----------------------------------------------------------
// What a printed piste map says beside its names: when each lift closes, what there is at
// each hub, and how much there is to ski at each difficulty. The texts are added while the
// game makes its own labels, so that it measures and places them together.
using DistanceTextFn = void*(__fastcall*)(void* result, double centimetres);
DistanceTextFn g_distanceText = nullptr; // the game's own, in the player's units
using HourTextFn = void*(__fastcall*)(void* result, float hour);
HourTextFn g_hourText = nullptr;         // the game's own, in the player's clock format
using MakeLiftLabelFn = std::uintptr_t(__fastcall*)(std::uintptr_t mapWidget,
                                                    std::uintptr_t item, bool showSymbol);
MakeLiftLabelFn g_originalMakeLiftLabel = nullptr;
using MakeHubLabelFn = std::uintptr_t(__fastcall*)(std::uintptr_t mapWidget, std::uintptr_t hub,
                                                   const RC::Unreal::FText* elevation);
MakeHubLabelFn g_originalMakeHubLabel = nullptr;

struct InformationApi {
    bool textReady = false, liftsReady = false, buildingsReady = false;
    RC::Unreal::UFunction* setText = nullptr;
    RC::Unreal::UFunction* addChild = nullptr;
    RC::Unreal::UFunction* centreInColumn = nullptr; // UVerticalBoxSlot::SetHorizontalAlignment
    RC::Unreal::UFunction* centreInRow = nullptr;    // UHorizontalBoxSlot::SetVerticalAlignment
    RC::Unreal::UFunction* alignInRow = nullptr;     // UHorizontalBoxSlot::SetHorizontalAlignment
    RC::Unreal::UFunction* padInRow = nullptr;       // UHorizontalBoxSlot::SetPadding
    RC::Unreal::UFunction* sizeInRow = nullptr;      // UHorizontalBoxSlot::SetSize
    RC::Unreal::UFunction* setOpacity = nullptr;     // UWidget::SetRenderOpacity
    RC::Unreal::UFunction* setScale = nullptr;       // UWidget::SetRenderScale
    std::size_t fontHeight = 0;                      // FSlateFontInfo::Size
    std::size_t legendRows = 0;                      // UResortMapViewWidget::LegendRows
    std::size_t legendStats = 0;                     // UResortMapViewWidget::LegendStats
    RC::Unreal::UClass* rowClass = nullptr;          // UHorizontalBox
    RC::Unreal::UClass* columnClass = nullptr;       // UVerticalBox
    RC::Unreal::UClass* registryClass = nullptr;     // UPlaceableRegistrySubsystem
    std::size_t lifts = 0, buildings = 0;
    RC::Unreal::UFunction* getPlaceableId = nullptr;
    RC::Unreal::UFunction* getLocation = nullptr;
    std::size_t openHour = 0, closeHour = 0, hubId = 0, capabilities = 0, preview = 0;
} g_info;

using Guid = std::array<std::uint64_t, 2>;
std::map<Guid, float> g_liftClosing;             // by the lift's ID
std::map<Guid, std::uint32_t> g_hubCapabilities; // what its buildings offer, by the hub's ID
std::vector<Vector3D> g_buildingPlaces;          // of all buildings with a purpose
bool g_facilitiesKnown = false;                  // then a hub that is not in that list has none
std::vector<std::byte> g_symbolFont;             // from the current map's lift labels
int g_liftTimesAdded = 0, g_hubsSeen = 0, g_hubsMarked = 0, g_signsRemoved = 0, g_peaksHidden = 0;
int g_informationPasses = 0, g_totalPasses = 0;

struct FacilitySymbol { std::uint32_t capability; const wchar_t* symbol; };
constexpr std::uint32_t kTicketOffice = 65536;
constexpr FacilitySymbol kFacilitySymbols[] = { // EBuildingCapability
    {kTicketOffice, L"\U0001F3AB"},  // ticket office: ticket
    {128, L"\U0001F3BF"},    // ski rental: skis
    {64, L"\U0001F393"},     // ski school: graduation cap
    {131072, L"\u26D1"},     // ski patrol: rescue helmet
    {1, L"\U0001F374"},      // food: fork and knife
    {4, L"\U0001F37A"},      // apres-ski: beer mug
    {32, L"\U0001F6CF"},     // lodging: bed
    {256, L"\U0001F6CD"},    // shop: shopping bags
};

bool has_ticket_office(const Guid& hub) {
    const auto found = g_hubCapabilities.find(hub);
    return found != g_hubCapabilities.end() && (found->second & kTicketOffice);
}

bool has_ticket_office(std::uintptr_t hubRecord) {
    Guid id{};
    return read_at(hubRecord, id) && has_ticket_office(id);
}

struct Hub { Guid id{}; Vector3D low{}, high{}; std::wstring name; };

// The hubs on the map in the game's order; none if one of them cannot be read.
std::vector<Hub> read_hubs(std::uintptr_t sourceContext) {
    const ArrayHeader records = hub_records(sourceContext);
    std::vector<Hub> hubs(static_cast<std::size_t>(records.num));
    for (std::int32_t i = 0; i < records.num; ++i) {
        const auto record = hub_record(records, i);
        auto& hub = hubs[static_cast<std::size_t>(i)];
        if (!read_at(record, hub.id) || !read_at(record + kHubBoxOffset, hub.low) ||
            !read_at(record + kHubBoxOffset + sizeof(Vector3D), hub.high)) return {};
        hub.name = text_at(record + kHubNameOffset);
    }
    return hubs;
}

// Whether a place is in a hub's box or at most 20 m beside it.
bool in_hub(const Hub& hub, const Vector3D& p) {
    constexpr double kMargin = 2000.0;
    return p.x >= hub.low.x - kMargin && p.x <= hub.high.x + kMargin &&
           p.y >= hub.low.y - kMargin && p.y <= hub.high.y + kMargin;
}

// Notes when the lifts close and which buildings stand in which hub.
void refresh_resort_facts(std::uintptr_t mapWidget, std::uintptr_t sourceContext) {
    g_liftClosing.clear();
    g_hubCapabilities.clear();
    g_buildingPlaces.clear();
    g_symbolFont.clear();
    g_facilitiesKnown = false;
    g_liftTimesAdded = g_hubsSeen = g_hubsMarked = g_signsRemoved = g_peaksHidden = 0;
    if (!mapWidget || !sourceContext || !(g_info.liftsReady || g_info.buildingsReady)) return;
    const auto registry = world_subsystem(mapWidget, g_info.registryClass);
    if (!registry) return;
    const auto each = [&](std::size_t offset, const auto& use) {
        const ArrayHeader list = read_list(registry + offset, 16384);
        for (std::int32_t i = 0; i < list.num; ++i) {
            std::uintptr_t actor = 0;
            if (read_at(list.data + static_cast<std::uintptr_t>(i) * 8, actor) && actor) use(actor);
        }
    };
    if (g_info.liftsReady && g_liftTimes == 1) {
        each(g_info.lifts, [](std::uintptr_t lift) {
            float open = 0.f, close = 0.f;
            Guid id{};
            if (!read_at(lift + g_info.openHour, open) || !read_at(lift + g_info.closeHour, close) ||
                !(close > open) || close - open >= 23.99f) return; // runs day and night
            reinterpret_cast<RC::Unreal::UObject*>(lift)->ProcessEvent(g_info.getPlaceableId, &id);
            g_liftClosing[id] = close;
        });
    }
    int buildings = 0, byId = 0, byPlace = 0;
    std::vector<Hub> hubs;
    if (g_info.buildingsReady && (g_hubFacilities == 1 || g_easiestWay == 1 || !map_left_alone()))
        hubs = read_hubs(sourceContext);
    if (!hubs.empty()) {
        each(g_info.buildings, [&](std::uintptr_t building) {
            std::uint8_t preview = 0;
            std::uint32_t capabilities = 0;
            Guid id{};
            if (!read_at(building + g_info.preview, preview) || preview ||
                !read_at(building + g_info.capabilities, capabilities) || !capabilities ||
                !read_at(building + g_info.hubId, id)) return;
            ++buildings;
            Vector3D place{};
            reinterpret_cast<RC::Unreal::UObject*>(building)->ProcessEvent(g_info.getLocation, &place);
            g_buildingPlaces.push_back(place);
            const auto own = std::find_if(hubs.begin(), hubs.end(), [&](const Hub& hub) { return hub.id == id; });
            if (own != hubs.end()) {
                g_hubCapabilities[id] |= capabilities;
                ++byId;
                return;
            }
            // It does not say which hub it belongs to: the one it stands in, if any.
            const Hub* nearest = nullptr;
            double best = std::numeric_limits<double>::infinity();
            for (const auto& hub : hubs) {
                if (!in_hub(hub, place)) continue;
                const double distance = std::hypot(place.x - (hub.low.x + hub.high.x) / 2,
                                                   place.y - (hub.low.y + hub.high.y) / 2);
                if (distance < best) { best = distance; nearest = &hub; }
            }
            if (!nearest) return;
            g_hubCapabilities[nearest->id] |= capabilities;
            ++byPlace;
        });
        g_facilitiesKnown = buildings > 0;
    }
    if (g_informationPasses < 6)
        write_status("RESORT: lifts_with_closing_time=" + std::to_string(g_liftClosing.size()) +
                     " buildings=" + std::to_string(buildings) + " hubs=" +
                     std::to_string(hubs.size()) + " placed_by_id=" + std::to_string(byId) +
                     " placed_by_position=" + std::to_string(byPlace));
}

void report_map_information() {
    if (g_informationPasses++ < 6)
        write_status("INFORMATION: lift_times=" + std::to_string(g_liftTimesAdded) +
                     " hubs=" + std::to_string(g_hubsSeen) +
                     " hubs_with_symbols=" + std::to_string(g_hubsMarked) +
                     " signs_removed=" + std::to_string(g_signsRemoved) +
                     " altitude_markers_hidden=" + std::to_string(g_peaksHidden) +
                     " symbol_font=" + (g_symbolFont.empty() ? "missing" : "found"));
}

// The first text in a widget, or the first that is a symbol.
RC::Unreal::UObject* find_text(RC::Unreal::UObject* widget, bool symbol, int depth = 0) {
    if (!widget || depth > 6) return nullptr;
    if (widget->IsA(g_textBlockClass)) {
        if (!symbol) return widget;
        const auto text = shown_text(widget);
        return !text.empty() && text.front() >= 0x2300 ? widget : nullptr;
    }
    for (auto* child : children_of(widget))
        if (auto* found = find_text(child, symbol, depth + 1)) return found;
    return nullptr;
}

constexpr std::uint8_t kAlignCentre = 2, kAlignRight = 3; // the engine's alignments, in both directions

void set_text(RC::Unreal::UObject* widget, const std::wstring& value) {
    const RC::Unreal::FText text(value.c_str());
    alignas(8) std::array<std::byte, RC::Unreal::FText::MaxStorageSize> params{};
    text.CopyBorrowedTo(params.data());
    widget->ProcessEvent(g_info.setText, params.data());
}

// The game's record of a row in its legend: a weak pointer to its widget +0x00, its kind
// +0x08 and, if that is a difficulty, which one +0x09.
constexpr std::size_t kLegendRowsOffset = kLegendRowCountOffset - 8, kLegendRowBytes = 12;
ArrayHeader legend_rows(std::uintptr_t mapWidget) {
    return read_list(mapWidget ? mapWidget + kLegendRowsOffset : 0, 64);
}

// The panel with those rows; null if they are not all in it.
RC::Unreal::UObject* legend_row_list(std::uintptr_t mapWidget, const ArrayHeader& rows) {
    RC::Unreal::UObject* list = nullptr;
    return rows.num && g_info.legendRows && read_at(mapWidget + g_info.legendRows, list) &&
           child_count(list) >= rows.num ? list : nullptr;
}

// Adds a widget to a row or column. Returns its slot; null if it fails.
RC::Unreal::UObject* add_child(RC::Unreal::UObject* box, RC::Unreal::UObject* child) {
    CanvasAddChildParams params{child, nullptr};
    if (child) box->ProcessEvent(g_info.addChild, &params);
    return params.result;
}

// Halfway up its row, with this much space to the left.
void place_in_row(RC::Unreal::UObject* slot, float left) {
    if (!slot) return;
    std::uint8_t centre = kAlignCentre;
    MarginParam margin{left, 0.f, 0.f, 0.f};
    slot->ProcessEvent(g_info.centreInRow, &centre);
    slot->ProcessEvent(g_info.padInRow, &margin);
}

void take_rest_of_row(RC::Unreal::UObject* slot) {
    struct { float value = 1.f; std::uint8_t rule = 1, pad[3]{}; } fill; // FSlateChildSize
    slot->ProcessEvent(g_info.sizeInRow, &fill);
}

// Adds a text to a box, in the colour of one of the game's own. Returns its slot.
RC::Unreal::UObject* add_text(RC::Unreal::UObject* box, RC::Unreal::UObject* like,
                              std::vector<std::byte> font, float height, float opacity,
                              const std::wstring& value) {
    const auto* colour = like->GetValuePtrByPropertyNameInChain<void>(STR("ColorAndOpacity"));
    SlateColorParam tint{};
    if (!colour || font.size() != g_layout.fontSize || !safe_copy(&tint, colour, sizeof(tint)))
        return nullptr;
    tint.a *= opacity;
    std::memcpy(font.data() + g_info.fontHeight, &height, sizeof(height));
    auto* text = create_widget(g_textBlockClass, box);
    if (!text) return nullptr;
    text->ProcessEvent(g_setFontFn, font.data());
    text->ProcessEvent(g_setColorFn, &tint);
    set_text(text, value);
    return add_child(box, text);
}

float font_height(const std::vector<std::byte>& font) {
    float height = 0.f;
    std::memcpy(&height, font.data() + g_info.fontHeight, sizeof(height));
    return height;
}

std::uintptr_t __fastcall hooked_make_lift_label(std::uintptr_t mapWidget, std::uintptr_t item,
                                                 bool showSymbol) {
    const auto result = g_originalMakeLiftLabel(mapWidget, item, showSymbol);
    auto* label = reinterpret_cast<RC::Unreal::UObject*>(result);
    if (!label || !item) return result;
    if (g_symbolFont.empty() && g_hubFacilities == 1)
        if (auto* symbol = find_text(label, true)) copy_text_font(symbol, g_symbolFont);
    Guid id{};
    if (g_liftTimes != 1 || !showSymbol || !g_hourText || !read_at(item + kSourceRecordIdOffset, id)) return result;
    const auto closing = g_liftClosing.find(id);
    if (closing == g_liftClosing.end()) return result;
    // The plate holds one row: the lift's symbol, then its name. Zoomed out, the game
    // leaves out the symbol, and so this leaves out the time.
    auto* row = child_at(label, 0);
    auto* name = find_text(child_at(row, child_count(row) - 1), false);
    std::vector<std::byte> font;
    if (!name || !copy_text_font(name, font)) return result;
    RC::Unreal::FText hour;
    g_hourText(&hour, closing->second);
    const float height = font_height(font) * 0.9f;
    auto* slot = add_text(row, name, std::move(font), height, 1.f, L"\u00B7 " + hour.ToString());
    if (!slot) return result;
    place_in_row(slot, 4.f);
    ++g_liftTimesAdded;
    return result;
}

// Hides the altitude on a peak. The game places it among the other labels, so it gets no
// size either, which would push names aside.
void empty_peak_marker(RC::Unreal::UObject* marker) {
    if (!marker->IsA(g_borderClass)) return;
    if (auto* text = child_at(marker, 0)) set_widget_visibility(text, kCollapsed);
    MarginParam none{};
    marker->ProcessEvent(g_borderSetPaddingFn, &none);
    set_widget_visibility(marker, kCollapsed);
    ++g_peaksHidden;
}

// Takes the sign from behind a hub's texts, which become dark with a light edge. All but
// the name get larger as well: without a sign, small texts are hard to read.
void remove_hub_sign(RC::Unreal::UObject* label) {
    constexpr float kLarger = 1.15f;
    constexpr std::int32_t kOutline = 3;
    std::vector<std::byte> brush;
    if (!label->IsA(g_borderClass) || !copy_background(label, brush)) return;
    brush[g_layout.brushDrawAs] = std::byte{0}; // nothing at all
    label->ProcessEvent(g_borderSetBrushFn, brush.data());
    bool name = true; // the first text
    for_each_text(label, [&](RC::Unreal::UObject* text) {
        std::vector<std::byte> font;
        if (!std::exchange(name, false) && copy_text_font(text, font)) {
            const float height = font_height(font) * kLarger;
            std::memcpy(font.data() + g_info.fontHeight, &height, sizeof(height));
            text->ProcessEvent(g_setFontFn, font.data());
        }
        apply_outlined_map_text(text, false, kOutline);
    });
    ++g_signsRemoved;
}

// Gives all texts in a widget a colour, and their outline another; that stays as it is if
// there is none.
void colour_texts(RC::Unreal::UObject* widget, const std::array<float, 4>& fill,
                  const std::array<float, 4>* edge, int& changed) {
    for_each_text(widget, [&](RC::Unreal::UObject* text) {
        std::vector<std::byte> font;
        if (!copy_text_font(text, font)) return;
        if (edge) std::memcpy(font.data() + g_layout.fontOutlineColor, edge->data(), sizeof(*edge));
        set_text_style(text, font, fill);
        ++changed;
    });
}

// Makes the sign of a hub dark and its texts light, like those of the lifts.
void darken_hub_sign(RC::Unreal::UObject* label) {
    std::vector<std::byte> brush;
    if (!label->IsA(g_borderClass) || !copy_background(label, brush)) return;
    std::memcpy(brush.data() + g_layout.brushTintColor, g_darkColor.data(), sizeof(g_darkColor));
    brush[g_layout.brushTintRule] = std::byte{0}; // this colour, not an inherited one
    label->ProcessEvent(g_borderSetBrushFn, brush.data());
    int changed = 0;
    colour_texts(label, g_lightColor, nullptr, changed);
}

void add_facility_symbols(RC::Unreal::UObject* label, const Guid& id, bool onSign);

std::uintptr_t __fastcall hooked_make_hub_label(std::uintptr_t mapWidget, std::uintptr_t hub,
                                                const RC::Unreal::FText* elevation) {
    const auto result = g_originalMakeHubLabel(mapWidget, hub, elevation);
    auto* label = reinterpret_cast<RC::Unreal::UObject*>(result);
    ++g_hubsSeen;
    Guid id{};
    if (!label || !hub || !read_at(hub, id)) return result;
    const bool onSign = map_left_alone() || !g_facilitiesKnown || has_ticket_office(id);
    if (g_hubFacilities == 1 && !g_symbolFont.empty()) add_facility_symbols(label, id, onSign);
    if (!onSign) remove_hub_sign(label);
    else if (!map_left_alone()) darken_hub_sign(label);
    return result;
}

void add_facility_symbols(RC::Unreal::UObject* label, const Guid& id, bool onSign) {
    const auto capabilities = g_hubCapabilities.find(id);
    if (capabilities == g_hubCapabilities.end()) return;
    std::vector<const wchar_t*> symbols;
    for (const auto& facility : kFacilitySymbols)
        if (capabilities->second & facility.capability) symbols.push_back(facility.symbol);
    auto* column = child_at(label, 0); // the name, then the altitude
    auto* name = child_at(column, 0);
    auto* altitude = child_count(column) == 2 ? child_at(column, 1) : nullptr;
    auto* nameText = find_text(name, false);
    if (symbols.empty() || !nameText) return;

    // One row if it fits, otherwise two of about the same width. Widgets have no size yet
    // at this point, so this counts in symbols: the altitude is as wide as three.
    constexpr float kHeight = 13.f;
    const float spacing = onSign ? 4.f : 6.f; // room for the light edges
    constexpr std::size_t kWidest = 7;
    const std::size_t lead = altitude ? 3 : 0;
    const std::size_t firstRow = symbols.size() + lead <= kWidest
        ? symbols.size()
        : std::max<std::size_t>(2, (symbols.size() + 1 - lead) / 2);
    const auto add_row = [&]() -> RC::Unreal::UObject* {
        auto* row = create_widget(g_info.rowClass, column);
        auto* slot = add_child(column, row);
        std::uint8_t centre = kAlignCentre;
        if (slot) slot->ProcessEvent(g_info.centreInColumn, &centre);
        return slot ? row : nullptr;
    };
    auto* row = add_row();
    if (!row) return;
    if (altitude) {
        // "2,100 m - " and then the symbols; no dash without a sign. Adding a widget
        // to a box takes it out of the one it was in.
        auto* altitudeText = find_text(altitude, false);
        std::vector<std::byte> font;
        place_in_row(add_child(row, altitude), 0.f);
        if (onSign && altitudeText && copy_text_font(altitudeText, font)) {
            const float height = font_height(font);
            place_in_row(add_text(row, altitudeText, std::move(font), height, 1.f, L"-"), spacing);
        }
    }
    for (std::size_t i = 0; i < symbols.size(); ++i) {
        if (i == firstRow && !(row = add_row())) break;
        const float left = child_count(row) ? spacing : 0.f;
        place_in_row(add_text(row, nameText, g_symbolFont, kHeight, 1.f, symbols[i]), left);
    }
    ++g_hubsMarked;
}

// The game's legend has a row for each difficulty: a symbol and its name. This puts the
// number and total length of its runs at the right-hand end.
void update_legend_totals(std::uintptr_t mapWidget) {
    const ArrayHeader rows = legend_rows(mapWidget);
    auto* list = legend_row_list(mapWidget, rows);
    if (map_left_alone() || !g_info.textReady || !g_distanceText || !list) return;
    std::array<int, 4> runs{};
    std::array<double, 4> lengths{};
    for (const auto& fact : g_trailFacts) {
        if (!fact.trail || fact.difficulty >= runs.size()) continue;
        ++runs[fact.difficulty];
        lengths[fact.difficulty] += fact.length;
    }
    int written = 0;
    for (std::int32_t i = 0; i < rows.num; ++i) {
        const auto record = rows.data + static_cast<std::size_t>(i) * kLegendRowBytes;
        std::uint8_t kind = 0xFF, difficulty = 0xFF;
        if (!read_at(record + 8, kind) || !read_at(record + 9, difficulty) ||
            kind != kDifficultyRow || difficulty >= runs.size()) continue;
        auto* row = child_at(list, i);
        const auto parts = child_count(row);
        std::wstring value;
        if (runs[difficulty]) {
            RC::Unreal::FText distance;
            g_distanceText(&distance, lengths[difficulty]);
            value = std::to_wstring(runs[difficulty]) + (runs[difficulty] == 1 ? L" run \u00B7 " : L" runs \u00B7 ") +
                    distance.ToString();
        }
        if (parts == 3) { // added earlier
            if (auto* text = find_text(child_at(row, 2), false)) { set_text(text, value); ++written; }
            continue;
        }
        auto* name = parts == 2 && !value.empty() ? find_text(child_at(row, 1), false) : nullptr;
        std::vector<std::byte> font;
        if (!name || !copy_text_font(name, font)) continue;
        const float height = font_height(font);
        auto* slot = add_text(row, name, std::move(font), height, 0.75f, value);
        if (!slot) continue;
        std::uint8_t right = kAlignRight;
        take_rest_of_row(slot);
        slot->ProcessEvent(g_info.alignInRow, &right);
        place_in_row(slot, 14.f);
        ++written;
    }
    if (g_totalPasses++ < 8) {
        double total = 0.0;
        for (const double length : lengths) total += length;
        write_status("TOTALS: rows=" + std::to_string(written) + " runs=" +
                     std::to_string(runs[0]) + "/" + std::to_string(runs[1]) + "/" +
                     std::to_string(runs[2]) + "/" + std::to_string(runs[3]) +
                     " metres=" + std::to_string(static_cast<long long>(total / 100.0)));
    }
}

// The game's own total above the rows counts bowls differently. This shows the sum of the
// rows, so that the legend agrees with itself. The line is found by the game's number in
// it; with imperial units it gives an area and stays as it is.
void update_legend_length(std::uintptr_t mapWidget, std::uintptr_t sourceContext) {
    constexpr std::size_t kTotalLengthOffset = 0x98; // centimetres
    constexpr double kShown = 10000.0;               // lengths are shown to 0.1 km
    double gameTotal = 0.0;
    RC::Unreal::UObject* list = nullptr;
    if (map_left_alone() || !g_info.textReady || !g_info.legendStats || !g_distanceText ||
        !read_at(sourceContext + kTotalLengthOffset, gameTotal) || !(gameTotal > 0.0) ||
        !(gameTotal < 1e10) || !read_at(mapWidget + g_info.legendStats, list) || !list) return;
    std::map<std::uint8_t, double> lengths;
    for (const auto& fact : g_trailFacts)
        if (fact.trail) lengths[fact.difficulty] += fact.length;
    double total = 0.0;
    for (const auto& [difficulty, length] : lengths) total += std::round(length / kShown) * kShown;
    if (total <= 0.0) return;
    RC::Unreal::FText before, after;
    g_distanceText(&before, gameTotal);
    g_distanceText(&after, total);
    const std::wstring old = before.ToString(), replacement = after.ToString();
    bool found = false, done = false;
    for (auto* child : children_of(list, 64)) {
        auto* text = find_text(child, false);
        std::wstring line = shown_text(text);
        const auto at = old.empty() ? std::wstring::npos : line.find(old);
        done = done || line.find(replacement) != std::wstring::npos;
        if (at == std::wstring::npos) continue;
        found = true;
        if (old != replacement) set_text(text, line.replace(at, old.size(), replacement));
        break;
    }
    if (g_informationPasses < 8)
        write_status("LENGTH: game_metres=" + std::to_string(static_cast<long long>(gameTotal / 100.0)) +
                     " shown_metres=" + std::to_string(static_cast<long long>(total / 100.0)) +
                     " line=" + (found ? "replaced" : done ? "already replaced" : "not found"));
}

void resolve_information_functions() {
    g_info.setOpacity = find_function(L"/Script/UMG.Widget:SetRenderOpacity", sizeof(float));
    g_info.setScale = find_function(L"/Script/UMG.Widget:SetRenderScale", sizeof(Vector2D));
    g_info.setText = find_function(L"/Script/UMG.TextBlock:SetText", 0x10);
    g_info.addChild = find_function(L"/Script/UMG.PanelWidget:AddChild", sizeof(CanvasAddChildParams));
    g_info.centreInColumn = find_function(L"/Script/UMG.VerticalBoxSlot:SetHorizontalAlignment", 1);
    g_info.centreInRow = find_function(L"/Script/UMG.HorizontalBoxSlot:SetVerticalAlignment", 1);
    g_info.alignInRow = find_function(L"/Script/UMG.HorizontalBoxSlot:SetHorizontalAlignment", 1);
    g_info.padInRow = find_function(L"/Script/UMG.HorizontalBoxSlot:SetPadding", sizeof(MarginParam));
    g_info.sizeInRow = find_function(L"/Script/UMG.HorizontalBoxSlot:SetSize", 8);
    g_info.rowClass = find_class(L"/Script/UMG.HorizontalBox");
    g_info.columnClass = find_class(L"/Script/UMG.VerticalBox");
    g_info.textReady = g_layout.ready && g_info.setText && g_info.addChild && g_info.centreInColumn &&
        g_info.centreInRow && g_info.alignInRow && g_info.padInRow && g_info.sizeInRow &&
        g_info.rowClass && g_info.columnClass &&
        find_offset(L"/Script/SlateCore.SlateFontInfo", L"Size", sizeof(float), g_info.fontHeight) &&
        g_info.fontHeight + sizeof(float) <= g_layout.fontSize;
    constexpr const wchar_t* kMap = L"/Script/SkiResortSimulator.ResortMapViewWidget";
    find_offset(kMap, L"LegendRows", 8, g_info.legendRows);
    find_offset(kMap, L"LegendStats", 8, g_info.legendStats);
    constexpr const wchar_t* kRegistry = L"/Script/SkiResortSimulator.PlaceableRegistrySubsystem";
    constexpr const wchar_t* kLift = L"/Script/SkiResortSimulator.LiftActor";
    constexpr const wchar_t* kBuilding = L"/Script/SkiResortSimulator.BuildingActor";
    g_info.registryClass = find_class(kRegistry);
    g_info.getPlaceableId =
        find_function(L"/Script/SkiResortSimulator.PlaceableActor:GetPlaceableId", sizeof(Guid));
    g_info.getLocation = find_function(L"/Script/Engine.Actor:K2_GetActorLocation", sizeof(Vector3D));
    const bool registry = g_info.registryClass && g_world.subsystemLibrary && g_world.getSubsystem;
    g_info.liftsReady = registry && g_info.getPlaceableId &&
        find_offset(kRegistry, L"Lifts", sizeof(ArrayHeader), g_info.lifts) &&
        find_offset(kLift, L"OpenHour", sizeof(float), g_info.openHour) &&
        find_offset(kLift, L"CloseHour", sizeof(float), g_info.closeHour);
    g_info.buildingsReady = registry && g_info.rowClass && g_info.getLocation &&
        find_offset(kRegistry, L"Buildings", sizeof(ArrayHeader), g_info.buildings) &&
        find_offset(kBuilding, L"EffectiveCapabilities", sizeof(std::uint32_t), g_info.capabilities) &&
        find_offset(kBuilding, L"HubId", sizeof(Guid), g_info.hubId) &&
        find_offset(kBuilding, L"bIsPreview", 1, g_info.preview);
}

// --- Easiest way down ---------------------------------------------------------
// Pointing at a hub lights up the gentlest way to ski from there to a hub with a
// ticket office. Trails join where the game says they do: at its own junctions,
// which its guests use as well, and at hubs.
struct WayVertex { int trail; std::size_t link; }; // trail -1: a place, numbered by `link`

struct TrailNetwork {
    struct Link { double at; int place; };
    struct Trail {
        std::int32_t index = -1; // source record
        bool bowl = false, closed = false;
        int level = 2;           // 0 green, 1 blue, 2 red, 3 black
        std::vector<Vector3D> line; // downhill; down the middle of a bowl
        std::vector<double> along;
        std::vector<Link> links; // sorted from top to bottom
    };
    bool built = false;
    std::vector<Trail> trails;
    std::vector<Hub> hubs;       // the first places; the junctions follow
    std::vector<std::vector<WayVertex>> places;
};
TrailNetwork g_network; // of the current map; built when first needed

std::vector<double> distances_along(const std::vector<Vector3D>& line) {
    std::vector<double> along(line.size(), 0.0);
    for (std::size_t i = 1; i < line.size(); ++i)
        along[i] = along[i - 1] + std::hypot(line[i].x - line[i - 1].x, line[i].y - line[i - 1].y,
                                             line[i].z - line[i - 1].z);
    return along;
}

// The place on a trail nearest to a point: how far along it, and how far off.
std::pair<double, double> nearest_on_trail(const TrailNetwork::Trail& trail, const Vector3D& p) {
    double best = std::numeric_limits<double>::infinity(), at = 0.0;
    const auto& line = trail.line;
    for (std::size_t i = 1; i < line.size(); ++i) {
        const Vector3D a = line[i - 1], b = line[i];
        const double dx = b.x - a.x, dy = b.y - a.y, length = dx * dx + dy * dy;
        double t = length > 1e-9
            ? std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / length, 0.0, 1.0) : 0.0;
        double off = std::hypot(a.x + dx * t - p.x, a.y + dy * t - p.y);
        if (trail.bowl) { // a bowl is as wide as it likes: go by height instead
            const double fall = b.z - a.z;
            t = std::abs(fall) > 1e-9 ? std::clamp((p.z - a.z) / fall, 0.0, 1.0) : 0.0;
            off = std::abs(a.z + fall * t - p.z);
        }
        if (off < best) {
            best = off;
            at = trail.along[i - 1] + (trail.along[i] - trail.along[i - 1]) * t;
        }
    }
    return {at, best};
}

void build_trail_network(std::uintptr_t mapWidget, std::uintptr_t sourceContext) {
    constexpr double kLooseEnd = 4000.0; // a trail's end this close to another trail joins it
    TrailNetwork network;
    const ArrayHeader items = source_records(sourceContext);
    network.hubs = read_hubs(sourceContext);
    const auto subsystem = world_subsystem(mapWidget, g_world.trailMapClass);
    ArrayHeader nodes{};
    if (!items.num || network.hubs.empty() || !subsystem || !read_at(subsystem + g_world.junctions, nodes) ||
        nodes.num < 0 || nodes.num > 16384 || nodes.max < nodes.num || (nodes.num && !nodes.data)) return;

    std::unordered_map<std::int32_t, int> byId; // the game's trail ID
    for (std::int32_t i = 0; i < items.num; ++i) {
        const auto* facts = trail_facts(i);
        if (!facts || !facts->trail) continue;
        const auto record = source_record(items, i);
        std::uint8_t ringed = 0, closed = 0;
        auto line = record_points(record);
        if (line.size() < 2 || !read_at(record + kSourceRecordRingOffset, ringed) ||
            !read_at(record + kSourceRecordClosedOffset, closed)) continue;
        TrailNetwork::Trail trail;
        trail.index = i;
        trail.closed = closed != 0;
        trail.level = facts->difficulty <= 3 ? facts->difficulty : 2;
        const auto ring = ringed ? line : std::vector<Vector3D>{};
        if (ringed) {
            trail.bowl = true;
            line = slice_centerline(line);
        } else if (index_is_replaced_bowl(i)) {
            trail.bowl = true;
        } else if (facts->uphill) {
            std::reverse(line.begin(), line.end());
        }
        if (line.size() < 2) continue;
        trail.line = std::move(line);
        trail.along = distances_along(trail.line);
        // Hubs: you can ski in from the first point that touches one, and out from the last.
        for (std::size_t h = 0; h < network.hubs.size(); ++h) {
            double first = std::numeric_limits<double>::infinity(), last = -1.0;
            const auto touch = [&](double at) { first = std::min(first, at); last = std::max(last, at); };
            for (std::size_t k = 0; k < trail.line.size(); ++k)
                if (in_hub(network.hubs[h], trail.line[k])) touch(trail.along[k]);
            for (const auto& p : ring)
                if (in_hub(network.hubs[h], p)) touch(nearest_on_trail(trail, p).first);
            if (last < 0.0) continue;
            trail.links.push_back({first, static_cast<int>(h)});
            if (last > first) trail.links.push_back({last, static_cast<int>(h)});
        }
        if (facts->id >= 0) byId[facts->id] = static_cast<int>(network.trails.size());
        network.trails.push_back(std::move(trail));
    }

    // The game's junctions.
    int places = static_cast<int>(network.hubs.size()), joined = 0, distant = 0;
    for (std::int32_t i = 0; i < nodes.num; ++i) {
        const auto node = nodes.data + static_cast<std::uintptr_t>(i) * g_world.junctionSize;
        Vector3D at{};
        ArrayHeader ids{};
        if (!read_at(node + g_world.junctionPosition, at) || !read_at(node + g_world.junctionTrails, ids) ||
            ids.num < 0 || ids.num > 256 || ids.max < ids.num || (ids.num && !ids.data)) return;
        int met = 0;
        for (std::int32_t k = 0; k < ids.num; ++k) {
            std::int32_t id = -1;
            if (!read_at(ids.data + static_cast<std::uintptr_t>(k) * 4, id)) return;
            const auto found = byId.find(id);
            if (found == byId.end()) continue;
            auto& trail = network.trails[static_cast<std::size_t>(found->second)];
            const auto [along, off] = nearest_on_trail(trail, at);
            if (off > 10000.0) ++distant; // 100 m: not what this plugin expects
            trail.links.push_back({along, places});
            ++met;
        }
        if (met > 1) ++joined;
        ++places;
    }

    // Trails that end beside another one without a junction there.
    int loose = 0, dead = 0;
    for (std::size_t t = 0; t < network.trails.size(); ++t) {
        const auto& trail = network.trails[t];
        const double end = trail.along.back();
        if (std::any_of(trail.links.begin(), trail.links.end(),
                        [&](const auto& link) { return link.at > end - kLooseEnd; })) continue;
        double best = std::numeric_limits<double>::infinity(), at = 0.0;
        int other = -1;
        for (std::size_t o = 0; o < network.trails.size(); ++o) {
            if (o == t || network.trails[o].bowl) continue;
            const auto [along, off] = nearest_on_trail(network.trails[o], trail.line.back());
            if (off < best) { best = off; at = along; other = static_cast<int>(o); }
        }
        if (other < 0 || best > kLooseEnd) { ++dead; continue; }
        network.trails[t].links.push_back({end, places});
        network.trails[static_cast<std::size_t>(other)].links.push_back({at, places});
        ++places;
        ++loose;
    }

    network.places.resize(static_cast<std::size_t>(places));
    for (std::size_t t = 0; t < network.trails.size(); ++t) {
        auto& links = network.trails[t].links;
        std::stable_sort(links.begin(), links.end(), [](const auto& a, const auto& b) { return a.at < b.at; });
        for (std::size_t i = 0; i < links.size(); ++i)
            network.places[static_cast<std::size_t>(links[i].place)].push_back({static_cast<int>(t), i});
    }
    network.built = true;
    const auto bases = std::count_if(network.hubs.begin(), network.hubs.end(),
                                     [](const Hub& hub) { return has_ticket_office(hub.id); });
    const auto closed = std::count_if(network.trails.begin(), network.trails.end(),
                                      [](const auto& trail) { return trail.closed; });
    write_status("WAY DOWN network: trails=" + std::to_string(network.trails.size()) +
                 " with_id=" + std::to_string(byId.size()) + " closed=" + std::to_string(closed) +
                 " hubs=" + std::to_string(network.hubs.size()) + " bases=" + std::to_string(bases) +
                 " junctions=" + std::to_string(nodes.num) + " joining=" + std::to_string(joined) +
                 " far_off=" + std::to_string(distant) + " loose_ends_joined=" + std::to_string(loose) +
                 " dead_ends=" + std::to_string(dead));
    g_network = std::move(network);
}

// The hardest skiing counts first: any amount of a lower level is better than some
// of a higher one, and a closed trail is worst of all.
using WayCost = std::array<double, 5>; // closed, black, red, blue, green: centimetres

// Find the ways from a hub and put one of them in g_wayDown: the gentlest to each hub
// with a ticket office, the gentlest of all first. Returns false if there is none.
bool find_way_down(std::size_t start, std::size_t choice) {
    const auto& network = g_network;
    if (start >= network.hubs.size()) return false;
    const auto is_base = [&](std::size_t hub) { return has_ticket_office(network.hubs[hub].id); };
    if (is_base(start)) return false;

    // Number the vertices: the places, then every link of every trail.
    std::vector<std::size_t> offset;
    std::size_t count = network.places.size();
    for (const auto& trail : network.trails) { offset.push_back(count); count += trail.links.size(); }
    WayCost never;
    never.fill(std::numeric_limits<double>::infinity());
    std::vector<WayCost> cost(count, never);
    std::vector<std::size_t> before(count, count);
    std::vector<bool> done(count, false);
    std::vector<int> trailOf(count, -1);
    for (std::size_t t = 0; t < network.trails.size(); ++t)
        for (std::size_t i = 0; i < network.trails[t].links.size(); ++i)
            trailOf[offset[t] + i] = static_cast<int>(t);

    using Entry = std::pair<WayCost, std::size_t>;
    std::priority_queue<Entry, std::vector<Entry>, std::greater<>> queue;
    const auto reach = [&](std::size_t vertex, const WayCost& c, std::size_t from) {
        if (!(c < cost[vertex])) return;
        cost[vertex] = c;
        before[vertex] = from;
        queue.push({c, vertex});
    };
    reach(start, WayCost{}, count);
    std::vector<std::size_t> goals;
    while (!queue.empty()) {
        const auto [c, vertex] = queue.top();
        queue.pop();
        if (done[vertex]) continue;
        done[vertex] = true;
        if (vertex < network.hubs.size() && is_base(vertex)) {
            // Closed trails only count if there is no other way down at all.
            if (goals.empty() || !(c[0] > 0.0)) goals.push_back(vertex);
            continue;
        }
        if (trailOf[vertex] < 0) {
            for (const auto& link : network.places[vertex])
                reach(offset[static_cast<std::size_t>(link.trail)] + link.link, c, vertex);
            continue;
        }
        const auto t = static_cast<std::size_t>(trailOf[vertex]);
        const auto& trail = network.trails[t];
        const std::size_t i = vertex - offset[t];
        const auto place = static_cast<std::size_t>(trail.links[i].place);
        reach(place, c, vertex);
        if (place < network.hubs.size() && is_base(place)) continue; // the way ends here
        if (i + 1 < trail.links.size()) {
            WayCost next = c;
            const double length = trail.links[i + 1].at - trail.links[i].at;
            if (trail.closed) next[0] += length;
            next[static_cast<std::size_t>(4 - trail.level)] += length;
            reach(vertex + 1, next, vertex);
        }
    }
    std::size_t goal = goals.empty() ? count : goals[choice % goals.size()];
    if (goal == count) {
        // No base below: go to the lowest hub that can be reached.
        double lowest = network.hubs[start].low.z;
        for (std::size_t h = 0; h < network.hubs.size(); ++h)
            if (done[h] && h != start && network.hubs[h].low.z < lowest) {
                lowest = network.hubs[h].low.z;
                goal = h;
            }
        if (goal == count) return false;
    }

    std::vector<std::string> names;
    for (std::size_t v = goal; before[v] < count; v = before[v]) {
        const std::size_t u = before[v];
        if (trailOf[v] < 0 || trailOf[u] != trailOf[v]) continue;
        const auto t = static_cast<std::size_t>(trailOf[v]);
        const auto& trail = network.trails[t];
        const double from = trail.links[u - offset[t]].at, to = trail.links[v - offset[t]].at;
        if (!(to > from)) continue;
        auto& part = g_wayDown.parts[trail.index];
        if (part.line.empty()) {
            part.bowl = trail.bowl;
            part.line = trail.line;
            part.along = trail.along;
            names.push_back(std::to_string(trail.index) + ":" + std::to_string(trail.level));
        }
        part.ranges.emplace_back(from, to);
    }
    if (g_wayDown.parts.empty()) return false;
    g_wayDown.start = static_cast<std::int32_t>(start);
    g_wayDown.goal = static_cast<std::int32_t>(goal);
    if (goals.empty()) goals.push_back(goal);
    g_wayDown.choice = choice % goals.size();
    g_wayDown.ends.clear();
    for (const std::size_t to : goals) {
        WayEnd end{network.hubs[to].name};
        end.closed = cost[to][0] > 0.0;
        for (int level = 0; level < 4; ++level) {
            const double length = cost[to][static_cast<std::size_t>(4 - level)];
            end.length += length;
            if (length > 0.0) end.hardest = level;
        }
        g_wayDown.ends.push_back(std::move(end));
    }
    static int reports = 0;
    if (reports++ < 80) {
        std::string way;
        for (auto name = names.rbegin(); name != names.rend(); ++name) way += " " + *name;
        const auto& c = cost[goal];
        const auto metres = [](double v) { return std::to_string(static_cast<int>(v / 100.0)); };
        write_status("WAY DOWN: " + ascii(network.hubs[start].name) + " -> " + ascii(network.hubs[goal].name) +
                     " green=" + metres(c[4]) + " blue=" + metres(c[3]) + " red=" + metres(c[2]) +
                     " black=" + metres(c[1]) + " closed=" + metres(c[0]) + " way=" + std::to_string(g_wayDown.choice + 1) + "/" +
                     std::to_string(g_wayDown.ends.size()) + " trails(index:level)=" + way);
    }
    return true;
}

// Lines are drawn where the camera sees them, so follow it.
void project_way_down(std::uintptr_t mapWidget) {
    if (!g_wayDown.active || g_wayDown.mapWidget != mapWidget) return;
    const auto camera = map_camera(mapWidget);
    if (g_wayDown.version && camera == g_wayDown.camera) return;
    static std::uint64_t versions = 0;
    g_wayDown.camera = camera;
    g_wayDown.version = ++versions;
    for (auto& [index, part] : g_wayDown.parts) {
        part.projected.clear();
        if (!camera) continue;
        for (const auto& p : part.line) {
            const bool ahead = camera->depth(p) > 1.0;
            part.projected.push_back(ahead ? camera->project(p) : Vector2D{1e12, 1e12});
        }
    }
}

// The mouse is on a hub. The game highlights the trails of the way down as if they belonged
// to a legend row: while it looks through the records, its list of rows is a single
// "terrain park" row of this mod's.
bool highlight_way_down(std::uintptr_t mapWidget) {
    std::uint8_t kind = 0;
    std::int32_t hub = -1, row = -1;
    if (g_easiestWay != 1 || !g_hubTargetReadable || !g_world.junctionsReady ||
        !read_at(mapWidget + kTargetKindOffset, kind) || kind != kHubLabel ||
        !read_at(mapWidget + kTargetKindOffset + 4, hub) || hub < 0 ||
        !read_at(mapWidget + kHoveredLegendRowOffset, row) || row >= 0) return false;
    const auto source = g_resolveWeakObject(mapWidget + kLegendSourceOffset);
    if (!source) return false;
    if (!g_network.built) build_trail_network(mapWidget, source);
    if (hub != g_wayTurn.start) g_wayTurn = {hub, 0, std::chrono::steady_clock::now()};
    if (!g_network.built || !find_way_down(static_cast<std::size_t>(hub), g_wayTurn.choice)) {
        g_wayDown = {};
        return false;
    }
    std::uintptr_t layer = 0;
    read_at(mapWidget + kMapStrokeLayerOffset, layer);
    g_wayDown.mapWidget = mapWidget;
    g_wayDown.layer = layer;
    g_wayDown.active = true;
    project_way_down(mapWidget);

    struct Row { std::int32_t object = -1, serial = 0; std::uint8_t kind = kTerrainParkRow, rest[3]{}; } mine;
    static_assert(sizeof(Row) == kLegendRowBytes);
    const auto list = mapWidget + kLegendRowsOffset;
    ArrayHeader rows{};
    const std::int32_t first = 0, none = -1;
    if (!read_at(list, rows)) return false;
    const ArrayHeader view{reinterpret_cast<std::uintptr_t>(&mine), 1, 1};
    g_originalHighlightLegend(mapWidget); // enlarges the hub's name and resets the legend
    safe_copy(reinterpret_cast<void*>(list), &view, sizeof(view));
    safe_copy(reinterpret_cast<void*>(mapWidget + kHoveredLegendRowOffset), &first, sizeof(first));
    highlight_records(mapWidget, [](std::int32_t i) { return g_wayDown.parts.count(i) != 0; });
    safe_copy(reinterpret_cast<void*>(list), &rows, sizeof(rows));
    safe_copy(reinterpret_cast<void*>(mapWidget + kHoveredLegendRowOffset), &none, sizeof(none));

    // The game dims every hub's name for a legend row. This brings back both ends.
    auto* canvas = label_canvas(mapWidget);
    std::vector<PlacedLabel> placed;
    if (!g_info.setOpacity || !g_info.setScale || !canvas || !read_placed_labels(mapWidget, placed)) return true;
    const auto children = canvas_children(canvas);
    for (const auto& item : placed) {
        if (item.category != kHubLabel ||
            (item.index != g_wayDown.start && item.index != g_wayDown.goal)) continue;
        const auto child = children.find(static_cast<std::uint32_t>(item.handle));
        if (child == children.end()) continue;
        float opacity = 1.f;
        Vector2D scale{1.12, 1.12}; // as the game does for the name under the mouse
        child->second->ProcessEvent(g_info.setOpacity, &opacity);
        child->second->ProcessEvent(g_info.setScale, &scale);
    }
    return true;
}

// --- Trail names in their trail's colour --------------------------------------
int g_colourPasses = 0;

void colour_trail_names(std::uintptr_t mapWidget) {
    if (g_nameColour != 1 || !g_layout.ready || !mapWidget) return;
    auto* canvas = label_canvas(mapWidget);
    std::uintptr_t layer = 0;
    ArrayHeader strokes{};
    std::vector<PlacedLabel> placed;
    if (!canvas || !read_at(mapWidget + kMapStrokeLayerOffset, layer) || !read_stroke_list(layer, strokes) ||
        !read_placed_labels(mapWidget, placed)) return;
    std::unordered_map<std::int32_t, std::array<float, 4>> colours;
    for (int i = 0; i < strokes.num; ++i) {
        const auto record = strokes.data + static_cast<std::uintptr_t>(i) * kStrokeBytes;
        std::int32_t index = -1;
        std::array<float, 4> color{};
        if (read_at(record + 0x38, index) && read_at(record + 0x20, color)) colours[index] = color;
    }
    const auto children = canvas_children(canvas);
    int names = 0, changed = 0;
    for (const auto& item : placed) {
        const auto* facts = trail_facts(item.index);
        const auto colour = colours.find(item.index);
        const auto child = children.find(static_cast<std::uint32_t>(item.handle));
        if (item.category != kLineLabel || !facts || !facts->trail || colour == colours.end() ||
            child == children.end()) continue;
        // Inverted bowl names keep light letters and take a coloured outline.
        const bool outline = g_textStyle == TextStyle::Inverted && index_is_replaced_bowl(item.index);
        ++names;
        const auto &fill = outline ? g_lightColor : colour->second, &edge = outline ? colour->second : g_lightColor;
        colour_texts(child->second, fill, &edge, changed);
    }
    if (g_colourPasses++ < 4)
        write_status("COLOUR: trail_names=" + std::to_string(names) +
                     " texts=" + std::to_string(changed));
}

// --- Curved names -------------------------------------------------------------
// A text widget can only be straight. A name on a bend is replaced by a row of
// one-letter texts in the same box, each moved and turned onto the line.

// Split a name into what is drawn as one letter. Empty if the letters of the
// script join up or change with their neighbours.
std::vector<std::wstring> split_letters(const std::wstring& text) {
    std::vector<std::wstring> result;
    bool joined = false;
    for (const wchar_t c : text) {
        if ((c >= 0x0590 && c <= 0x109F) || (c >= 0x1780 && c <= 0x18AF) ||
            (c >= 0xFB1D && c <= 0xFDFF) || (c >= 0xFE70 && c <= 0xFEFE)) return {};
        const bool attached = (c >= 0x0300 && c <= 0x036F) || (c >= 0x20D0 && c <= 0x20FF) ||
            (c >= 0xFE00 && c <= 0xFE0F) || (c >= 0xDC00 && c <= 0xDFFF) || c == 0x200D;
        if ((attached || joined) && !result.empty()) result.back().push_back(c);
        else result.emplace_back(1, c);
        joined = c == 0x200D;
    }
    return result;
}

Vector2D desired_size(RC::Unreal::UObject* widget) {
    Vector2D size{};
    if (widget) widget->ProcessEvent(g_along.getDesiredSize, &size);
    return size;
}

// Make the letters of a name and find out where the game's layout puts them.
bool make_letters(AlongLabel& label) {
    if (!label.letters.empty()) return true;
    auto* text = find_text(label.name, false);
    std::vector<std::byte> font;
    if (!g_info.textReady || !text || !copy_text_font(text, font)) return false;
    const auto parts = split_letters(shown_text(text));
    if (parts.size() < 2 || parts.size() > 64) return false;
    // The game shrinks long names with a scale box around the text.
    const Vector2D textSize = desired_size(text);
    if (!(textSize.x > 1.0)) return false;
    const double scale = label.name == text ? 1.0 : label.nameWidth / textSize.x;
    if (!(scale > 0.3 && scale < 1.5)) return false;

    const bool horizontal = label.root->IsA(g_info.rowClass);
    label.row = create_widget(g_info.rowClass, label.root);
    if (!label.row) return false;
    auto* rowSlot = add_child(label.root, label.row);
    if (!rowSlot) {
        label.row = nullptr;
        return false;
    }
    std::uint8_t centre = kAlignCentre;
    rowSlot->ProcessEvent(horizontal ? g_info.centreInRow : g_info.centreInColumn, &centre);
    const float height = font_height(font) * static_cast<float>(scale);
    bool complete = true;
    for (const auto& part : parts) {
        auto* slot = add_text(label.row, text, font, height, 1.f, part);
        if (!slot) { complete = false; break; }
        slot->ProcessEvent(g_info.centreInRow, &centre);
    }
    // Measure with only the letters (and a kept dot) showing.
    std::uint8_t nameVisibility = kHitTestInvisible;
    label.name->ProcessEvent(g_along.getVisibility, &nameVisibility);
    set_widget_visibility(label.name, kCollapsed);
    set_widget_visibility(label.row, kHitTestInvisible);
    set_dots_hidden(label, !label.keepDot);
    label.root->ProcessEvent(g_along.prepass, nullptr);
    label.curvedSize = desired_size(label.root);
    const Vector2D rowSize = desired_size(label.row);
    const double left = horizontal ? label.curvedSize.x - rowSize.x
                                   : (label.curvedSize.x - rowSize.x) / 2;
    const double middle = horizontal ? label.curvedSize.y / 2 : label.curvedSize.y - rowSize.y / 2;
    label.dotCentre = horizontal ? Vector2D{label.dotSize.x / 2, label.curvedSize.y / 2}
                                 : Vector2D{label.curvedSize.x / 2, label.dotSize.y / 2};
    double x = 0.0;
    std::vector<AlongLabel::Letter> letters;
    for (std::size_t i = 0; complete && i < parts.size(); ++i) {
        auto* letter = child_at(label.row, static_cast<std::int32_t>(i));
        const double width = desired_size(letter).x;
        if (!letter || !(width >= 0.0 && width < 400.0)) { complete = false; break; }
        letters.push_back({letter, 0.0, width, {left + x + width / 2, middle}});
        x += width;
    }
    set_widget_visibility(label.row, kCollapsed);
    set_widget_visibility(label.name, nameVisibility);
    // Separate letters are wider than the whole name by an outline each. Take
    // that off again. Any other difference means this is not the text shown.
    const double extra = (x - label.nameWidth) / static_cast<double>(parts.size() - 1);
    if (!complete || !(std::abs(extra) < label.size.y * 0.35)) return false;
    double along = 0.0;
    for (auto& letter : letters) {
        letter.along = along + letter.width / 2;
        along += letter.width - extra;
    }
    label.letters = std::move(letters);
    return true;
}

void show_curved(AlongLabel& label, const NamePlace& place) {
    if (label.shown != AlongLabel::Shown::Curved) {
        float straight = 0.f;
        label.root->ProcessEvent(g_along.setAngle, &straight);
        set_widget_visibility(label.name, kCollapsed);
        set_widget_visibility(label.row, kHitTestInvisible);
        label.shown = AlongLabel::Shown::Curved;
    }
    Vector2D corner{place.whole.cx - label.curvedSize.x / 2, place.whole.cy - label.curvedSize.y / 2};
    label.slot->ProcessEvent(g_along.setPosition, &corner);
    const auto shift_to = [&](const Vector2D& place, const Vector2D& centre) {
        return Vector2D{place.x - corner.x - centre.x, place.y - corner.y - centre.y};
    };
    const double start = kNameEndMargin + label.size.x - label.nameWidth; // after a kept dot
    for (const auto& letter : label.letters) {
        // Turn with a stretch of line, not with one point, so that neighbours agree.
        const double reach = std::max(letter.width, label.size.y) / 2;
        const Vector2D a = place.at(start + letter.along - reach);
        const Vector2D b = place.at(start + letter.along + reach);
        WidgetTransform transform{shift_to(place.at(start + letter.along), letter.centre)};
        transform.angle = degrees(std::atan2(b.y - a.y, b.x - a.x));
        letter.widget->ProcessEvent(g_along.setTransform, &transform);
    }
    if (label.keepDot) {
        Vector2D shift = shift_to(place.at(kNameEndMargin + label.dotSize.x / 2), label.dotCentre);
        label.dots.front().first->ProcessEvent(g_along.setTranslation, &shift);
    }
}

// Shows the whole name again instead of its letters.
void show_whole_name(AlongLabel& label) {
    if (label.shown != AlongLabel::Shown::Curved) return;
    set_widget_visibility(label.row, kCollapsed);
    set_widget_visibility(label.name, kHitTestInvisible);
}

// Moves the names onto their lines as the camera now sees them, after the map was built
// (`settled`) and whenever the camera has moved. In both cases the game has just put its
// labels at its own places for them.
void update_along_labels(std::uintptr_t mapWidget, bool settled, bool logResult) {
    g_nameGaps.clear();
    if (g_alongLabels.empty() || mapWidget != g_alongMapWidget) return;
    std::vector<PlacedLabel> placed;
    if (!read_placed_labels(mapWidget, placed) || !have_map_lines(mapWidget)) return;

    // Only widgets that the game still lists, as those exist.
    std::unordered_map<std::uint64_t, const PlacedLabel*> current;
    for (const auto& label : placed) current[label.handle] = &label;
    std::erase_if(g_alongLabels, [&](const AlongLabel& label) {
        return !current.count(label.handle); });

    std::vector<LabelBox> fixedBoxes; // labels that keep the game's position
    std::unordered_set<std::uint64_t> movable;
    for (const auto& label : g_alongLabels) movable.insert(label.handle);
    for (const auto& label : placed)
        if (!movable.count(label.handle) && !g_coveredLabels.count(label.handle))
            fixedBoxes.push_back(label.box);
    auto* canvas = label_canvas(mapWidget);
    const auto legend = legend_area(mapWidget, canvas);
    if (legend) fixedBoxes.push_back(*legend);
    if (const auto slider = panel_area(distance_slider_panel(mapWidget), canvas)) fixedBoxes.push_back(*slider);

    // A trail split into several strokes uses the one with the most points.
    std::unordered_map<std::int32_t, const StrokePath*> strokeByIndex;
    for (const auto* source : {&lines_in_reach(), &bowls_in_reach()}) {
        for (const auto& stroke : *source) {
            if (stroke.points.empty()) continue;
            auto& best = strokeByIndex[stroke.index];
            if (!best || stroke.points.size() > best->points.size()) best = &stroke;
        }
    }
    const auto stroke_of = [&](const AlongLabel& label) -> const StrokePath* {
        const auto found = strokeByIndex.find(label.sourceIndex);
        return found == strokeByIndex.end() ? nullptr : found->second;
    };
    if (settled) {
        // Names with the least room to move choose first.
        std::unordered_map<std::uint64_t, double> slack;
        for (const auto& label : g_alongLabels) {
            const auto* stroke = stroke_of(label);
            slack[label.handle] = stroke ? path_length(stroke->points) / label.size.x : 0.0;
        }
        std::stable_sort(g_alongLabels.begin(), g_alongLabels.end(),
            [&](const AlongLabel& a, const AlongLabel& b) {
                return slack[a.handle] < slack[b.handle]; });
    }

    AlongSurroundings around;
    around.viewport = map_viewport(mapWidget);
    static LineMap lineMap; // static to keep its memory
    bool built = false;
    around.lines = [&]() -> const LineMap& {
        if (!std::exchange(built, true)) lineMap.build(lines_in_reach(), around.viewport);
        return lineMap;
    };
    struct Choice { bool rejected = false; AlongResult result{}; NamePlace place{}; double fraction = -1.0; };
    std::vector<Choice> choices(g_alongLabels.size());
    const auto is_covered = [&](std::size_t i) {
        return g_coveredLabels.count(g_alongLabels[i].handle) != 0; };
    for (std::size_t i = 0; i < choices.size(); ++i) choices[i].rejected = is_covered(i);
    int counts[4]{}, missing = 0, curvedNames = 0, unsplit = 0;
    // A name that does not fit goes back to the game's position, where it can
    // cover a name placed earlier. Choose again around it when that happens.
    const int passes = settled ? 4 : 1;
    for (int pass = 0; pass < passes; ++pass) {
        around.boxes = fixedBoxes;
        around.names.clear();
        for (std::size_t i = 0; i < choices.size(); ++i)
            if (choices[i].rejected && !is_covered(i)) around.boxes.push_back(current[g_alongLabels[i].handle]->box);
        bool again = false;
        for (std::size_t i = 0; i < choices.size(); ++i) {
            auto& choice = choices[i];
            if (choice.rejected) continue;
            auto& label = g_alongLabels[i];
            const auto* stroke = stroke_of(label);
            if (!stroke) {
                ++missing;
            } else {
                const auto previous = g_alongFractions.find(label.sourceIndex);
                const auto choose = [&](bool curved) {
                    choice.result = choose_along_position(*stroke, label.size, curved,
                        previous == g_alongFractions.end() ? -1.0 : previous->second,
                        !settled, around, choice.place, choice.fraction);
                };
                choose(label.name != nullptr);
                if (choice.result == AlongResult::Placed && !choice.place.curve.empty() &&
                    !make_letters(label)) {
                    label.name = nullptr; // keep this one straight
                    ++unsplit;
                    choose(false);
                }
                // A straight name may cut across kinks that a curved one cannot follow.
                if (choice.result == AlongResult::NoRoom && label.name) choose(false);
                if (choice.result == AlongResult::Placed) {
                    around.names.push_back(name_discs(choice.place, label.size));
                    continue;
                }
                ++counts[static_cast<int>(choice.result)];
            }
            choice.rejected = true;
            around.boxes.push_back(current[label.handle]->box);
            again = true;
        }
        if (!again) break;
    }

    for (std::size_t i = 0; i < choices.size(); ++i) {
        auto& label = g_alongLabels[i];
        const auto& choice = choices[i];
        if (choice.rejected) {
            // The game has already placed this label; undo only our changes.
            set_dots_hidden(label, false);
            if (label.shown != AlongLabel::Shown::Game) {
                show_whole_name(label);
                float angle = 0.f;
                label.root->ProcessEvent(g_along.setAngle, &angle);
                if (label.keepDot) {
                    Vector2D none{};
                    label.dots.front().first->ProcessEvent(g_along.setTranslation, &none);
                }
                label.shown = AlongLabel::Shown::Game;
            }
            continue;
        }
        ++counts[static_cast<int>(AlongResult::Placed)];
        const NameGap& gap = choice.place.whole;
        set_dots_hidden(label, !label.keepDot);
        g_alongFractions[label.sourceIndex] = choice.fraction;
        g_nameGaps[label.sourceIndex] = name_gaps(choice.place.parts());
        if (!choice.place.curve.empty()) {
            ++curvedNames;
            show_curved(label, choice.place);
            set_widget_visibility(label.root, kHitTestInvisible);
            continue;
        }
        if (label.shown != AlongLabel::Shown::Straight) {
            show_whole_name(label);
            Vector2D pivot{label.anchor.x / label.rootSize.x, label.anchor.y / label.rootSize.y};
            label.root->ProcessEvent(g_along.setPivot, &pivot);
            if (label.keepDot)
                label.dots.front().first->ProcessEvent(g_along.setTranslation, &label.dotShift);
            label.shown = AlongLabel::Shown::Straight;
        }
        float angle = degrees(std::atan2(gap.uy, gap.ux));
        label.root->ProcessEvent(g_along.setAngle, &angle);
        Vector2D position{
            gap.cx + gap.ux * label.anchorShift - label.anchor.x,
            gap.cy + gap.uy * label.anchorShift - label.anchor.y};
        label.slot->ProcessEvent(g_along.setPosition, &position);
        // The game hides labels whose own anchor has left the screen.
        set_widget_visibility(label.root, kHitTestInvisible);
    }
    if (logResult) {
        write_status("ALONG labels=" + std::to_string(g_alongLabels.size()) +
            " placed=" + std::to_string(counts[0]) + " curved=" + std::to_string(curvedNames) +
            " unsplit=" + std::to_string(unsplit) +
            " too_short=" + std::to_string(counts[1]) +
            " no_room=" + std::to_string(counts[2]) + " crowded=" + std::to_string(counts[3]) +
            " no_stroke=" + std::to_string(missing) +
            " hidden_bowl_lines=" + std::to_string(g_mapLines.bowls.size()) +
            " other_labels=" + std::to_string(fixedBoxes.size() - (legend ? 1 : 0)) +
            (legend ? " legend=" + std::to_string(static_cast<int>(legend->left)) + "," +
                      std::to_string(static_cast<int>(legend->top)) + "-" +
                      std::to_string(static_cast<int>(legend->right)) + "," +
                      std::to_string(static_cast<int>(legend->bottom))
                    : std::string(" legend=none")) +
            (around.viewport
                ? " viewport=" + std::to_string(static_cast<int>(around.viewport->right)) + "x" +
                  std::to_string(static_cast<int>(around.viewport->bottom))
                : std::string(" viewport=unknown")));
    }
}

// Collects the trail and lift labels of a map that was just built, and places them. A lift
// keeps its plate and symbol: the whole label turns onto its line.
void rebuild_along_labels(std::uintptr_t mapWidget, std::uintptr_t sourceContext) {
    g_alongLabels.clear();
    g_nameGaps.clear();
    g_strokesInstalled = false;
    const bool liftsAlong = g_liftNamePosition == 1;
    if (!g_along.ready || !(g_trailNamePosition != 0 || liftsAlong) || !mapWidget || !sourceContext) return;
    if (mapWidget != g_alongMapWidget) g_alongFractions.clear();
    g_alongMapWidget = mapWidget;

    const ArrayHeader records = source_records(sourceContext);
    auto* canvas = label_canvas(mapWidget);
    std::vector<PlacedLabel> placed;
    if (!records.num || !canvas || !read_placed_labels(mapWidget, placed)) return;
    g_nameGapsShown = true;

    const auto childByIndex = canvas_children(canvas);
    for (const auto& item : placed) {
        std::uint8_t shape = 0xFF; // 0 = trail or bowl, 1 = lift
        if (item.category != kLineLabel || item.index < 0 || item.index >= records.num ||
            !read_at(source_record(records, item.index), shape) ||
            !(shape == 0 ? g_trailNamePosition != 0 : shape == 1 && liftsAlong)) continue;
        const auto found = childByIndex.find(static_cast<std::uint32_t>(item.handle));
        if (found == childByIndex.end()) continue;
        AlongLabel label;
        label.handle = item.handle;
        label.sourceIndex = item.index;
        label.root = found->second;
        label.slot = canvas_slot_of(label.root);
        if (!label.slot || !contains_text(label.root)) continue;
        if (shape == 0) {
            // A name on a plate has to stay straight.
            const bool plate = g_textStyle == TextStyle::WhitePlate && index_is_replaced_bowl(item.index);
            const bool bends = g_trailNamePosition == kNamesCurved && !plate &&
                (label.root->IsA(g_info.rowClass) || label.root->IsA(g_info.columnClass));
            for (auto* child : children_of(label.root, 8)) {
                if (contains_text(child)) {
                    if (bends) label.name = child;
                    continue;
                }
                std::uint8_t visibility = 0;
                child->ProcessEvent(g_along.getVisibility, &visibility);
                label.dots.emplace_back(child, visibility);
            }
        }
        // Measured as the game does it: with the dot, if that stays, and then the name alone.
        Vector2D dotSize{};
        if (hides_bowl_lines(g_strokeStyle) && index_is_replaced_bowl(item.index) &&
            label.dots.size() == 1) {
            label.root->ProcessEvent(g_along.prepass, nullptr);
            label.root->ProcessEvent(g_along.getDesiredSize, &label.rootSize);
            label.dots.front().first->ProcessEvent(g_along.getDesiredSize, &dotSize);
            label.keepDot = dotSize.x > 1.0 && dotSize.x < 100.0 &&
                            dotSize.y > 1.0 && dotSize.y < 100.0;
        }
        set_dots_hidden(label, true);
        label.root->ProcessEvent(g_along.prepass, nullptr);
        label.root->ProcessEvent(g_along.getDesiredSize, &label.size);
        if (!(label.size.x > 1.0 && label.size.x < 4000.0 &&
              label.size.y > 1.0 && label.size.y < 400.0)) {
            set_dots_hidden(label, false);
            continue;
        }
        label.nameWidth = label.size.x;
        label.dotSize = dotSize;
        if (label.keepDot && label.rootSize.y > label.size.y + dotSize.y / 2) {
            // The game puts a bowl's dot above its name. Here it goes to the left, so that
            // both follow the trail: the middle of the name is on the line, and the dot
            // is drawn beside it.
            constexpr double kDotSpacing = 4.0; // as for the game's trail labels
            const Vector2D name = label.size;
            label.size.x = dotSize.x + kDotSpacing + name.x;
            label.size.y = std::max(name.y, dotSize.y);
            label.anchor = {label.rootSize.x / 2, label.rootSize.y - name.y / 2};
            label.anchorShift = (dotSize.x + kDotSpacing) / 2;
            label.dotShift = {-(name.x / 2 + kDotSpacing + dotSize.x / 2),
                              label.anchor.y - dotSize.y / 2};
        } else {
            if (label.keepDot) label.size = label.rootSize; // already side by side
            else label.rootSize = label.size;
            label.anchor = {label.rootSize.x / 2, label.rootSize.y / 2};
        }
        g_alongLabels.push_back(std::move(label));
    }
    update_along_labels(mapWidget, true, g_alongPasses++ < 60);
}

// The game runs this for every frame while the map is open. If the camera has moved, it
// hands over new lines and places its labels again.
using UpdateMapCameraFn = void(__fastcall*)(std::uintptr_t mapWidget, float deltaSeconds);
UpdateMapCameraFn g_originalUpdateMapCamera = nullptr;

void update_ground_shading(std::uintptr_t mapWidget);
void update_map_look(std::uintptr_t mapWidget, float deltaSeconds);
void update_map_tilt(std::uintptr_t mapWidget);
void find_checked_labels(std::uintptr_t mapWidget, std::uintptr_t sourceContext);
// Replaces the current face's lists of labels while the map is being built.
class LabelsInSight {
public:
    LabelsInSight(std::uintptr_t mapWidget, std::uintptr_t sourceContext);
    ~LabelsInSight();
    LabelsInSight(const LabelsInSight&) = delete;
    LabelsInSight& operator=(const LabelsInSight&) = delete;
private:
    struct List {
        std::uintptr_t address = 0; // 0 = left alone
        ArrayHeader original{};
        std::vector<std::int32_t> indices;
    };
    void replace(List& list, std::uintptr_t address, const ArrayHeader& original);
    List m_items, m_hubs;
};
void hide_covered_labels(std::uintptr_t mapWidget, const Vector3D& eye);
void hide_covered_places(std::uintptr_t mapWidget, const Vector3D& eye);
void raise_summit_labels(std::uintptr_t mapWidget, std::uintptr_t sourceContext);
void read_resort_ground(std::uintptr_t mapWidget, std::uintptr_t sourceContext);
bool update_clean_view(std::uintptr_t mapWidget);
bool clean_view_hides_names();
bool update_distance_slider(std::uintptr_t mapWidget);
void update_way_panel(std::uintptr_t mapWidget);
void put_back_labels(std::uintptr_t mapWidget);

void update_park_sight(std::uintptr_t mapWidget);

void __fastcall hooked_update_map_camera(std::uintptr_t mapWidget, float deltaSeconds) {
    g_strokesInstalled = false;
    g_originalUpdateMapCamera(mapWidget, deltaSeconds);
    project_way_down(mapWidget);
    update_map_look(mapWidget, deltaSeconds);
    update_map_tilt(mapWidget);
    const bool cleaned = update_clean_view(mapWidget); // before the slider, which notes that the map is open
    const bool slid = update_distance_slider(mapWidget) || cleaned;
    update_way_panel(mapWidget);
    if (slid) {
        update_line_facing(mapWidget);
        // The game only does this when the camera moves.
        if (!g_strokesInstalled) put_back_labels(mapWidget);
    }
    update_park_sight(mapWidget);
    update_ground_shading(mapWidget);
    const bool moved = g_strokesInstalled || slid;
    if (!moved && (g_alongLabels.empty() || mapWidget != g_alongMapWidget)) return;
    const auto camera = moved ? map_camera(mapWidget) : std::nullopt;
    if (camera) hide_covered_labels(mapWidget, camera->origin);
    if (!g_alongLabels.empty() && mapWidget == g_alongMapWidget) {
        std::uintptr_t canvas = 0;
        std::uint8_t visibility = kCollapsed;
        g_nameGapsShown = read_at(mapWidget + kMapLabelCanvasOffset, canvas) && canvas &&
            read_at(canvas + g_along.visibilityOffset, visibility) &&
            visibility != kCollapsed && visibility != kHidden && !clean_view_hides_names();
        if (moved) update_along_labels(mapWidget, false, false);
    }
    if (camera) hide_covered_places(mapWidget, camera->origin);
    g_strokesInstalled = false;
}

// The game builds the map when it opens, and for every other face of the resort. What this
// needs to know comes first; then its labels are changed and placed.
double __fastcall hooked_full_map_rebuild(std::uintptr_t mapWidget,
                                          std::uintptr_t a2,
                                          std::uintptr_t a3) {
    reload_visual_settings_if_changed();
    g_wayDown = {};
    g_wayTurn = {};
    g_network = {};
    refresh_trail_facts(mapWidget, a2);
    refresh_resort_facts(mapWidget, a2);
    read_resort_ground(mapWidget, a2);
    const double result = [&] {
        const LabelsInSight labels(mapWidget, a2);
        return g_originalFullMapRebuild(mapWidget, a2, a3);
    }();
    report_map_information();
    update_legend_totals(mapWidget);
    keep_legend_on_top(mapWidget);
    update_legend_length(mapWidget, a2);
    raise_summit_labels(mapWidget, a2);
    find_checked_labels(mapWidget, a2);
    const auto camera = map_camera(mapWidget);
    if (camera) hide_covered_labels(mapWidget, camera->origin);
    style_bowl_labels(mapWidget, a2);
    colour_trail_names(mapWidget);
    rebuild_along_labels(mapWidget, a2);
    if (camera) hide_covered_places(mapWidget, camera->origin);
    return result;
}

bool plausible_geometry(const std::vector<Vector3D>& p) {
    if (p.size() < 8 || p.size() > kMaxCenterlineBowlPoints) return false;
    for (const auto& q : p) {
        if (!std::isfinite(q.x) || !std::isfinite(q.y) || !std::isfinite(q.z)) return false;
        if (std::abs(q.x) > 1e9 || std::abs(q.y) > 1e9 || std::abs(q.z) > 1e9) return false;
    }
    return true;
}

// The line down the middle of a bowl, from top to bottom. At each of a number of heights it
// goes through the middle between those two places on the outline that are furthest apart.
// For a bowl with deep bays this is only roughly its middle.
std::vector<Vector3D> slice_centerline(const std::vector<Vector3D>& ring) {
    std::vector<Vector3D> result;
    if (!plausible_geometry(ring)) return result;
    double minZ = ring.front().z, maxZ = minZ;
    for (const auto& p : ring) {
        minZ = std::min(minZ, p.z);
        maxZ = std::max(maxZ, p.z);
    }
    const double relief = maxZ - minZ;
    if (relief < 200.0 || !std::isfinite(relief)) return result;

    struct Cross { double x, y; };
    for (int s = 0; s < kCenterlineSlices; ++s) {
        // Not quite from the very top to the very bottom, where the outline is only a point.
        const double fraction = 0.02 + 0.96 * static_cast<double>(s) / (kCenterlineSlices - 1);
        const double elevation = maxZ - relief * fraction;
        std::vector<Cross> intersections;
        intersections.reserve(ring.size());
        for (std::size_t i = 0; i < ring.size(); ++i) {
            const auto& a = ring[i];
            const auto& b = ring[(i + 1) % ring.size()];
            const double dz = b.z - a.z;
            if (std::abs(dz) < 1e-9) continue;
            const double t = (elevation - a.z) / dz;
            if (t >= 0.0 && t < 1.0) {
                intersections.push_back({a.x + t * (b.x - a.x),
                                         a.y + t * (b.y - a.y)});
            }
        }
        if (intersections.size() < 2) continue;
        double widest = -1.0;
        Cross center{};
        for (std::size_t i = 0; i < intersections.size(); ++i) {
            for (std::size_t j = i + 1; j < intersections.size(); ++j) {
                const double dx = intersections[i].x - intersections[j].x;
                const double dy = intersections[i].y - intersections[j].y;
                const double d2 = dx * dx + dy * dy;
                if (d2 > widest) {
                    widest = d2;
                    center = {(intersections[i].x + intersections[j].x) * 0.5,
                              (intersections[i].y + intersections[j].y) * 0.5};
                }
            }
        }
        if (widest < 1.0) continue;
        result.push_back({center.x, center.y, elevation});
    }
    if (result.size() < 8) return {};
    // Smoothed on the level only, so that it keeps going down.
    std::vector<Vector3D> smooth = result;
    for (std::size_t i = 1; i + 1 < result.size(); ++i) {
        smooth[i].x = (result[i-1].x + 2 * result[i].x + result[i+1].x) * 0.25;
        smooth[i].y = (result[i-1].y + 2 * result[i].y + result[i+1].y) * 0.25;
    }
    for (const auto& p : smooth) {
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) return {};
    }
    return smooth;
}

// Whether the copied records are what they should be. If their size was another one, most
// would have impossible lists of points or flags. What is in a list is checked later.
bool plausible_source_records(const std::vector<std::byte>& records, std::int32_t count, int& malformed) {
    malformed = 0;
    for (std::int32_t i = 0; i < count; ++i) {
        const auto* record = records.data() + static_cast<std::size_t>(i) * kSourceRecordBytes;
        ArrayHeader points{};
        std::uint8_t ring = 0;
        std::memcpy(&points, record + kSourceRecordPointsOffset, sizeof(points));
        std::memcpy(&ring, record + kSourceRecordRingOffset, sizeof(ring));
        if (ring > 1 || points.num < 0 || points.max < points.num || points.max > 1000000 ||
            (points.num > 0 && (points.data < 0x10000 || (points.data & 7) != 0))) ++malformed;
    }
    return malformed * 4 <= count;
}

// The line down the middle of each bowl, kept for as long as its outline stays the same.
struct BowlShape { std::vector<Vector3D> outline, centreline; };
std::unordered_map<std::int32_t, BowlShape> g_bowlShapes; // by source-record index

// Null if a record's points are not the outline of a bowl that can be drawn as a line.
const BowlShape* bowl_shape(std::int32_t index, const ArrayHeader& points) {
    auto& shape = g_bowlShapes[index];
    const auto count = static_cast<std::size_t>(points.num);
    const std::size_t bytes = count * sizeof(Vector3D);
    if (shape.outline.size() != count || !same_bytes(shape.outline.data(), points.data, bytes)) {
        shape.outline.resize(count);
        if (!safe_copy(shape.outline.data(), reinterpret_cast<const void*>(points.data), bytes)) {
            shape = {};
            return nullptr;
        }
        shape.centreline = slice_centerline(shape.outline);
    }
    return shape.centreline.size() >= 2 ? &shape : nullptr;
}

void set_bowl_rings(std::vector<BowlRing> rings) {
    if (rings == g_bowlRings) return;
    g_bowlRings = std::move(rings);
    ++g_bowlRingsVersion;
}

// The game makes the lines of its map from its data, for every frame in which the camera
// moves. It gets a copy of the data in which every bowl is a line down its middle instead of
// an outline. The game's own data stays as it is: its labels are placed by that.
unsigned char __fastcall hooked_generator(std::uintptr_t mapWidget,
                                          std::uintptr_t sourceContext,
                                          unsigned char rebuildMode,
                                          std::uintptr_t output) {
    reload_visual_settings_if_changed(0.5);
    const auto leave_as_it_is = [&] {
        g_drawnBowls.reset();
        return g_originalGenerator(mapWidget, sourceContext, rebuildMode, output);
    };
    if (map_left_alone()) {
        set_bowl_rings({});
        return leave_as_it_is();
    }
    const ArrayHeader originals = source_records(sourceContext);
    alignas(16) std::array<std::byte, kSourceContextBytes> context{};
    std::vector<std::byte> records(static_cast<std::size_t>(originals.num) * kSourceRecordBytes);
    if (!originals.num ||
        !safe_copy(context.data(), reinterpret_cast<const void*>(sourceContext), context.size()) ||
        !safe_copy(records.data(), reinterpret_cast<const void*>(originals.data), records.size()))
        return leave_as_it_is();
    if (int malformed = 0; !plausible_source_records(records, originals.num, malformed)) {
        write_status("WARNING: The map is left as it is: " + std::to_string(malformed) + " of " +
                     std::to_string(originals.num) + " records are not as expected.");
        return leave_as_it_is();
    }

    int bowls = 0;
    std::bitset<kMaxSourceRecords> drawn;
    std::vector<BowlRing> rings;
    g_parkRecords.clear();
    g_parkLinesVersion = 0;
    for (std::int32_t i = 0; i < originals.num; ++i) {
        auto* record = records.data() + static_cast<std::size_t>(i) * kSourceRecordBytes;
        std::uint8_t shape = 0, ring = 0;
        ArrayHeader points{};
        std::int32_t park = 0;
        std::memcpy(&shape, record, sizeof(shape));
        std::memcpy(&points, record + kSourceRecordPointsOffset, sizeof(points));
        std::memcpy(&ring, record + kSourceRecordRingOffset, sizeof(ring));
        std::memcpy(&park, record + kSourceRecordParkOffset, sizeof(park));
        if (park != 0) g_parkRecords.insert(i);
        // A bowl is a trail whose line is closed.
        if (shape != 0 || ring != 1 || points.num < 8 || points.num > kMaxCenterlineBowlPoints ||
            points.max < points.num || !points.data) continue;
        ++bowls;
        const auto* bowl = bowl_shape(i, points);
        if (!bowl) continue;
        if (shades_bowls(g_strokeStyle)) {
            constexpr std::size_t kMostPoints = 64; // plenty for a tinted area
            auto& outline = rings.emplace_back(BowlRing{i, {}});
            const std::size_t step = (bowl->outline.size() + kMostPoints - 1) / kMostPoints;
            for (std::size_t k = 0; k < bowl->outline.size(); k += step) outline.points.push_back(bowl->outline[k]);
        }
        const ArrayHeader line = array_header(bowl->centreline);
        constexpr std::uint8_t kOpen = 0;
        std::memcpy(record + kSourceRecordPointsOffset, &line, sizeof(line));
        std::memcpy(record + kSourceRecordRingOffset, &kOpen, sizeof(kOpen));
        drawn.set(static_cast<std::size_t>(i));
    }
    set_bowl_rings(std::move(rings));

    const ArrayHeader patched{reinterpret_cast<std::uintptr_t>(records.data()), originals.num, originals.num};
    std::memcpy(context.data() + kSourceRecordsOffset, &patched, sizeof(patched));
    static int logs = 0;
    if (logs++ < 12)
        write_status("Bowls: " + std::to_string(drawn.count()) + " of " + std::to_string(bowls) +
                     " drawn as a line, mode " + std::to_string(rebuildMode));
    const auto result = g_originalGenerator(mapWidget, reinterpret_cast<std::uintptr_t>(context.data()),
                                            rebuildMode, output);
    if (result) g_drawnBowls = drawn;
    else g_drawnBowls.reset();
    std::uintptr_t layer = 0;
    if (result && read_at(mapWidget + kMapStrokeLayerOffset, layer) && layer) g_mapStrokeLayer = layer;
    return result;
}

// Finds what tells where the legend's panel is on the screen. Without it, names along
// trails may cover the legend.
void resolve_legend_functions() {
    g_along.getGeometry = find_object<RC::Unreal::UFunction>(L"/Script/UMG.Widget:GetCachedGeometry");
    const std::size_t bytes = g_along.getGeometry ? parameter_bytes(g_along.getGeometry) : 0;
    g_along.getLocalSize = find_function(L"/Script/UMG.SlateBlueprintLibrary:GetLocalSize", bytes + sizeof(Vector2D));
    g_along.localToAbsolute =
        find_function(L"/Script/UMG.SlateBlueprintLibrary:LocalToAbsolute", bytes + 2 * sizeof(Vector2D));
    g_along.absoluteToLocal =
        find_function(L"/Script/UMG.SlateBlueprintLibrary:AbsoluteToLocal", bytes + 2 * sizeof(Vector2D));
    g_along.slateLibrary = find_object(L"/Script/UMG.Default__SlateBlueprintLibrary");
    if (g_along.slateLibrary && g_along.getLocalSize && g_along.localToAbsolute && g_along.absoluteToLocal &&
        bytes >= 16 && bytes % 8 == 0 && bytes <= 0xC0 &&
        find_offset(L"/Script/SkiResortSimulator.ResortMapViewWidget", L"LegendPanel", 0, g_along.legendOffset))
        g_along.geometryBytes = bytes;
    else
        write_status("WARNING: Names along trails may cover the legend.");
}

struct TiltedCamera {
    std::uintptr_t pawn = 0;
    std::size_t field = 0;           // the camera's pitch, yaw and roll, in degrees
    std::set<std::size_t> rejected;  // places that turned out to be something else
    bool confirmed = false;
    int trialFrames = 0;
    double trialFrom = 0.0, trialTo = 0.0;
    double base = 0.0;               // the game's own pitch
    double offset = 0.0;             // degrees added to it; more is flatter
    double written = 0.0;
};
struct MapTilt : TiltedCamera {
    RC::Unreal::UFunction* getPawn = nullptr;
    RC::Unreal::UClass* pawnClass = nullptr;
    bool ready = false;
    std::int32_t face = -1;
    POINT mouse{};
    bool dragging = false;
    int logs = 0, gameMoves = 0;
} g_tilt;

// Finds the camera, the trails and the junctions of the resort. Each is optional: without
// it the options that need it have no effect.
void resolve_world_functions() {
    g_world.getOwningPlayer = find_function(L"/Script/UMG.Widget:GetOwningPlayer", 8);
    g_world.getCameraManager =
        find_function(L"/Script/Engine.GameplayStatics:GetPlayerCameraManager", sizeof(CameraManagerParams));
    g_world.getCameraLocation = find_function(L"/Script/Engine.PlayerCameraManager:GetCameraLocation", sizeof(Vector3D));
    g_world.getCameraRotation = find_function(L"/Script/Engine.PlayerCameraManager:GetCameraRotation", sizeof(Vector3D));
    g_world.project =
        find_function(L"/Script/Engine.GameplayStatics:ProjectWorldToScreen", offsetof(ProjectParams, result) + 1);
    g_world.gameplay = find_object(L"/Script/Engine.Default__GameplayStatics");
    g_world.projectionReady = g_world.gameplay && g_world.getOwningPlayer && g_world.getCameraManager &&
        g_world.getCameraLocation && g_world.getCameraRotation && g_world.project;

    g_tilt.getPawn = find_function(L"/Script/Engine.Controller:K2_GetPawn", 8);
    g_tilt.pawnClass = find_class(L"/Script/SkiResortSimulator.SkiResortCameraPawn");
    g_tilt.ready = g_world.projectionReady && g_tilt.getPawn && g_tilt.pawnClass;

    g_world.getSubsystem = find_function(L"/Script/Engine.SubsystemBlueprintLibrary:GetWorldSubsystem",
                                         sizeof(WorldSubsystemParams));
    g_world.subsystemLibrary = find_object(L"/Script/Engine.Default__SubsystemBlueprintLibrary");
    g_world.trailMapClass = find_class(L"/Script/SkiResortSimulator.TrailMapSubsystem");
    auto* info = find_object<RC::Unreal::UStruct>(L"/Script/SkiResortSimulator.TrailInfo");
    auto* junction = find_object<RC::Unreal::UStruct>(L"/Script/SkiResortSimulator.TrailNode");
    std::size_t id = 1, start = 0;
    g_world.trailsReady = g_world.subsystemLibrary && g_world.getSubsystem &&
        find_offset(g_world.trailMapClass, L"RegisteredTrails", 0x50, g_world.trails) &&
        find_offset(info, L"TrailId", 4, id) && id == 0 &&
        find_offset(info, L"DisplayName", 0, g_world.name) &&
        find_offset(info, L"Curve", 0, g_world.curveStart) &&
        find_offset(L"/Script/SkiResortSimulator.TrailCurve", L"StartPoint", sizeof(Vector3D), start) &&
        find_offset(info, L"bIsGroomed", 1, g_world.groomed) &&
        find_offset(info, L"bNightSkiing", 1, g_world.night);
    if (g_world.trailsReady) {
        find_offset(info, L"Length", sizeof(float), g_world.length);
        g_world.curveStart += start;
        g_world.trailSize = static_cast<std::size_t>(info->GetStructureSize());
        g_world.trailsReady = g_world.trailSize > g_world.night && g_world.trailSize % 8 == 0 &&
                              g_world.trailSize <= 0x1000;
    }
    g_world.junctionsReady = g_world.trailsReady &&
        find_offset(g_world.trailMapClass, L"TrailNodes", sizeof(ArrayHeader), g_world.junctions) &&
        find_offset(junction, L"WorldPosition", sizeof(Vector3D), g_world.junctionPosition) &&
        find_offset(junction, L"ConnectedTrailIds", sizeof(ArrayHeader), g_world.junctionTrails);
    if (g_world.junctionsReady) {
        g_world.junctionSize = static_cast<std::size_t>(junction->GetStructureSize());
        g_world.junctionsReady = g_world.junctionSize % 8 == 0 && g_world.junctionSize <= 0x400 &&
            g_world.junctionSize >= g_world.junctionTrails + sizeof(ArrayHeader) &&
            g_world.junctionSize >= g_world.junctionPosition + sizeof(Vector3D);
    }
    const auto state = [](bool ready) { return ready ? "ready" : "unavailable"; };
    write_status(std::string("Resort: camera ") + state(g_world.projectionReady) + ", tilt " + state(g_tilt.ready) +
                 ", trails " + state(g_world.trailsReady) + ", junctions " + state(g_world.junctionsReady));
}

// Finds what moves labels. False if anything is missing.
bool resolve_along_label_functions() {
    g_along.setAngle = find_function(L"/Script/UMG.Widget:SetRenderTransformAngle", sizeof(float));
    g_along.setPivot = find_function(L"/Script/UMG.Widget:SetRenderTransformPivot", sizeof(Vector2D));
    g_along.setTranslation = find_function(L"/Script/UMG.Widget:SetRenderTranslation", sizeof(Vector2D));
    g_along.setTransform = find_function(L"/Script/UMG.Widget:SetRenderTransform", sizeof(WidgetTransform));
    g_along.setVisibility = find_function(L"/Script/UMG.Widget:SetVisibility", 1);
    g_along.getVisibility = find_function(L"/Script/UMG.Widget:GetVisibility", 1);
    g_along.prepass = find_function(L"/Script/UMG.Widget:ForceLayoutPrepass", 0);
    g_along.getDesiredSize = find_function(L"/Script/UMG.Widget:GetDesiredSize", sizeof(Vector2D));
    g_along.setPosition = find_function(L"/Script/UMG.CanvasPanelSlot:SetPosition", sizeof(Vector2D));
    g_along.getViewportSize =
        find_function(L"/Script/UMG.WidgetLayoutLibrary:GetViewportSize", sizeof(ViewportSizeParams));
    g_along.getViewportScale = find_function(L"/Script/UMG.WidgetLayoutLibrary:GetViewportScale",
                                             offsetof(ViewportScaleParams, result) + sizeof(float));
    g_along.layoutLibrary = find_object(L"/Script/UMG.Default__WidgetLayoutLibrary");
    resolve_legend_functions();
    return g_along.setAngle && g_along.setPivot && g_along.setTranslation && g_along.setTransform &&
           g_along.setVisibility && g_along.getVisibility && g_along.prepass && g_along.getDesiredSize &&
           g_along.setPosition && g_along.getViewportSize && g_along.getViewportScale && g_along.layoutLibrary &&
           find_offset(L"/Script/UMG.Widget", L"Visibility", 0, g_along.visibilityOffset);
}

// Finds the engine's widget classes, and the properties and functions that styling labels
// and making panels needs. False if anything is missing or not laid out as expected.
bool resolve_engine_layout() {
    using RC::Unreal::UStruct;
    g_textBlockClass = find_class(L"/Script/UMG.TextBlock");
    g_panelWidgetClass = find_class(L"/Script/UMG.PanelWidget");
    g_canvasPanelClass = find_class(L"/Script/UMG.CanvasPanel");
    g_canvasSlotClass = find_class(L"/Script/UMG.CanvasPanelSlot");
    g_borderClass = find_class(L"/Script/UMG.Border");
    g_contentWidgetClass = find_class(L"/Script/UMG.ContentWidget");
    if (!g_textBlockClass || !g_panelWidgetClass || !g_canvasPanelClass || !g_canvasSlotClass ||
        !g_borderClass || !g_contentWidgetClass) return false;

    // Where a property is and, if asked for, how large it is and its type if that is a struct.
    const auto field = [](UStruct* owner, const wchar_t* name, std::size_t& offset,
                          std::size_t* size = nullptr, UStruct** inner = nullptr) {
        if (!find_offset(owner, name, 0, offset)) return false;
        auto* property = owner->GetPropertyByNameInChain(name);
        if (size) *size = static_cast<std::size_t>(property->GetSize());
        if (!inner) return true;
        auto* holder = RC::Unreal::CastField<RC::Unreal::FStructProperty>(property);
        *inner = holder ? static_cast<UStruct*>(holder->GetStruct().Get()) : nullptr;
        return *inner != nullptr;
    };
    EngineLayout layout{};
    UStruct *font = nullptr, *fontOutline = nullptr, *brush = nullptr, *tint = nullptr, *brushOutline = nullptr;
    std::size_t fontOutlineOffset = 0, outlineSizeOffset = 0, outlineColorOffset = 0;
    std::size_t tintOffset = 0, specifiedOffset = 0, ruleOffset = 0;
    std::size_t brushOutlineOffset = 0, radiiOffset = 0, widthOffset = 0;
    std::size_t ignored = 0;
    if (!field(g_panelWidgetClass, L"Slot", layout.widgetSlot) || // that of any widget
        !field(g_canvasSlotClass, L"LayoutData", layout.slotLayout, &layout.slotLayoutSize) ||
        !field(g_canvasSlotClass, L"bAutoSize", layout.slotAutoSize) ||
        !field(g_canvasSlotClass, L"ZOrder", layout.slotZOrder) ||
        !field(g_textBlockClass, L"Font", ignored, &layout.fontSize, &font) ||
        !field(font, L"OutlineSettings", fontOutlineOffset, nullptr, &fontOutline) ||
        !field(fontOutline, L"OutlineSize", outlineSizeOffset) ||
        !field(fontOutline, L"OutlineColor", outlineColorOffset) ||
        !field(g_borderClass, L"Background", ignored, &layout.brushSize, &brush) ||
        !field(brush, L"TintColor", tintOffset, nullptr, &tint) ||
        !field(tint, L"SpecifiedColor", specifiedOffset) ||
        !field(tint, L"ColorUseRule", ruleOffset) ||
        !field(brush, L"DrawAs", layout.brushDrawAs) ||
        !field(brush, L"OutlineSettings", brushOutlineOffset, nullptr, &brushOutline) ||
        !field(brushOutline, L"CornerRadii", radiiOffset, &layout.brushCornerRadiiSize) ||
        !field(brushOutline, L"Width", widthOffset)) return false;
    layout.fontOutlineSize = fontOutlineOffset + outlineSizeOffset;
    layout.fontOutlineColor = fontOutlineOffset + outlineColorOffset;
    layout.brushTintColor = tintOffset + specifiedOffset;
    layout.brushTintRule = tintOffset + ruleOffset;
    layout.brushCornerRadii = brushOutlineOffset + radiiOffset;
    layout.brushOutlineWidth = brushOutlineOffset + widthOffset;
    // Everything written into a copy of a font or brush has to fit in it, and a Slate
    // colour has to be a colour and its rule, as in SlateColorParam.
    if (!(layout.fontSize >= layout.fontOutlineColor + 16 &&
          layout.fontSize >= layout.fontOutlineSize + 4 && layout.fontSize <= 0x400 &&
          layout.brushSize >= layout.brushTintColor + 16 &&
          layout.brushSize > layout.brushTintRule && layout.brushSize > layout.brushDrawAs &&
          layout.brushSize >= layout.brushCornerRadii + layout.brushCornerRadiiSize &&
          layout.brushSize >= layout.brushOutlineWidth + 4 && layout.brushSize <= 0x400 &&
          layout.slotLayoutSize > 0 && layout.slotLayoutSize <= 0x200 &&
          specifiedOffset == 0 && ruleOffset == offsetof(SlateColorParam, colorUseRule))) {
        write_status("WARNING: The engine's fonts, brushes or colours are not laid out as expected.");
        return false;
    }

    g_setFontFn = find_function(L"/Script/UMG.TextBlock:SetFont", layout.fontSize);
    g_setColorFn = find_function(L"/Script/UMG.TextBlock:SetColorAndOpacity", sizeof(SlateColorParam));
    g_getParentFn = find_function(L"/Script/UMG.Widget:GetParent", sizeof(void*));
    g_getChildrenCountFn = find_function(L"/Script/UMG.PanelWidget:GetChildrenCount", sizeof(std::int32_t));
    g_getChildAtFn = find_function(L"/Script/UMG.PanelWidget:GetChildAt", sizeof(GetPanelChildParams));
    g_panelRemoveChildFn =
        find_function(L"/Script/UMG.PanelWidget:RemoveChild", offsetof(RemoveChildParams, result) + 1);
    g_canvasAddChildFn = find_function(L"/Script/UMG.CanvasPanel:AddChildToCanvas", sizeof(CanvasAddChildParams));
    g_setContentFn = find_function(L"/Script/UMG.ContentWidget:SetContent", sizeof(CanvasAddChildParams));
    g_borderSetBrushFn = find_function(L"/Script/UMG.Border:SetBrush", layout.brushSize);
    g_borderSetPaddingFn = find_function(L"/Script/UMG.Border:SetPadding", sizeof(MarginParam));
    g_canvasSlotSetLayoutFn = find_function(L"/Script/UMG.CanvasPanelSlot:SetLayout", layout.slotLayoutSize);
    g_canvasSlotSetAutoSizeFn = find_function(L"/Script/UMG.CanvasPanelSlot:SetAutoSize", 1);
    g_canvasSlotSetZOrderFn = find_function(L"/Script/UMG.CanvasPanelSlot:SetZOrder", sizeof(std::int32_t));
    layout.ready = g_setFontFn && g_setColorFn && g_getParentFn && g_getChildrenCountFn && g_getChildAtFn &&
        g_panelRemoveChildFn && g_canvasAddChildFn && g_setContentFn && g_borderSetBrushFn &&
        g_borderSetPaddingFn && g_canvasSlotSetLayoutFn && g_canvasSlotSetAutoSizeFn && g_canvasSlotSetZOrderFn;
    g_layout = layout;
    return layout.ready;
}

// --- Ground shading --------------------------------------------------------------
// Lays each bowl's stripes or tint on the terrain as a real surface while the map
// is open, so that trees, lifts and buildings cover it. Without it, the shaded
// styles are painted over the finished picture instead.
struct GroundTransform {
    double rotation[4]{0, 0, 0, 1};
    double translation[4]{};
    double scale[4]{1, 1, 1, 0};
};
struct SpawnParams {
    RC::Unreal::UObject* context = nullptr; RC::Unreal::UClass* type = nullptr;
    GroundTransform transform{};
    std::uint8_t collision = 1; // always spawn
    std::uint8_t pad0[7]{};
    RC::Unreal::UObject* owner = nullptr;
    std::uint8_t scaleMethod = 1;
    std::uint8_t pad1[7]{};
    RC::Unreal::UObject* result = nullptr;
};
static_assert(sizeof(SpawnParams) == 0x90);
struct FinishSpawnParams {
    RC::Unreal::UObject* actor = nullptr; std::uint64_t pad = 0;
    GroundTransform transform{};
    std::uint8_t scaleMethod = 1;
    std::uint8_t pad1[7]{};
    RC::Unreal::UObject* result = nullptr;
};
static_assert(sizeof(FinishSpawnParams) == 0x80);
struct MeshSectionParams {
    std::int32_t section = 0, pad = 0;
    ArrayHeader vertices{}, triangles{}, normals{}, uv0{}, uv1{}, uv2{}, uv3{}, colors{}, tangents{};
    bool collision = false, srgb = false;
};
static_assert(offsetof(MeshSectionParams, collision) == 0x98);
struct DynamicMaterialParams {
    std::int32_t element = 0, pad = 0;
    RC::Unreal::UObject* source = nullptr;
    RC::Unreal::FName name{};
    RC::Unreal::UObject* result = nullptr;
};
static_assert(sizeof(DynamicMaterialParams) == 0x20);
struct ColorParams { RC::Unreal::FName name{}; std::array<float, 4> value{}; };
struct TerrainHeightParams { RC::Unreal::UObject* context; Vector2D location; float result; };

// The game's trail ribbon. Its opacity follows each corner, but it normally
// ignores what is in front of it; that is switched off while the map is open.
constexpr const wchar_t* kGroundRibbon = L"/Game/Materials/Decal/M_TrailRibbon.M_TrailRibbon";
constexpr float kGroundBrightness = 1.4f; // the scene's exposure darkens unlit colours
constexpr double kGroundBudget = 5.0;   // milliseconds of work per frame

struct GroundMesh {
    std::vector<Vector3D> points;
    std::vector<float> strength; // 0 at the outline to 1 inside
    std::vector<std::int32_t> triangles;
};
struct GroundObject { // an engine object, recognisable after it may have been deleted
    RC::Unreal::UObject* object = nullptr;
    std::int32_t index = 0;
    RC::Unreal::FName name{};
};
struct GroundBowl {
    std::int32_t index = 0;
    GroundObject actor;
    RC::Unreal::UObject* surface = nullptr; // belongs to the actor
    RC::Unreal::UObject* material = nullptr;
    GroundMesh mesh;        // the whole area
    std::uint64_t view = 0; // the view its stripes were last cut for
    std::array<float, 4> color{};
    float lit = 1.f, opacity = 0.f;
    std::uint64_t limit = 0; // the distance limit it was last drawn for
    bool done = false;
};
struct GroundShading {
    bool ready = false;
    RC::Unreal::UFunction *spawn = nullptr, *finish = nullptr, *section = nullptr, *material = nullptr,
        *color = nullptr, *height = nullptr, *destroy = nullptr;
    RC::Unreal::UObject *statics = nullptr, *terrain = nullptr;
    RC::Unreal::UClass* actorClass = nullptr;
    std::size_t meshOffset = 0;
    std::vector<GroundBowl> bowls;
    std::uint64_t rings = 0; // g_bowlRingsVersion of the outlines that are laid out
    StrokeStyle style = StrokeStyle::Hatched;
    bool active = false;
    int idleTicks = 0, frames = 0;
    double milliseconds = 0.0, longest = 0.0;
    std::size_t next = 0; // whose turn it is when there is more work than time
    int cuts = 0;
    GroundObject source;          // the material that the bowls' own ones are made from
    GroundObject changedMaterial; // the same, while its depth test is switched on
} g_ground;

GroundObject ground_object(RC::Unreal::UObject* object) {
    return {object, object->GetInternalIndex(), object->GetNamePrivate()};
}

// The same object is still in the same slot of the engine's object table. Guards
// against levels being unloaded while this plugin holds a pointer.
bool ground_object_alive(const GroundObject& held) {
    if (!held.object) return false;
    auto* item = RC::Unreal::UObjectArray::IndexToObject(held.index);
    return item && item->GetUObject() == held.object && !item->IsUnreachable() &&
           held.object->GetNamePrivate() == held.name;
}

void remove_ground_shading(const char* reason) {
    if (!g_ground.active) return;
    int built = 0, removed = 0;
    for (const auto& bowl : g_ground.bowls) {
        if (!bowl.actor.object) continue;
        ++built;
        if (!ground_object_alive(bowl.actor)) continue;
        bowl.actor.object->ProcessEvent(g_ground.destroy, nullptr);
        ++removed;
    }
    // Give the game its own material back the way it was.
    bool restored = false;
    if (ground_object_alive(g_ground.changedMaterial))
        if (auto* flag = find_flag(g_ground.changedMaterial.object->GetClassPrivate(), L"bDisableDepthTest")) {
            flag->SetPropertyValueInContainer(g_ground.changedMaterial.object, true);
            restored = flag->GetPropertyValueInContainer(g_ground.changedMaterial.object);
        }
    write_status("GROUND removed " + std::to_string(removed) + " of " + std::to_string(built) +
                 " surfaces: " + reason +
                 (g_ground.changedMaterial.object ? restored ? "; material restored"
                                                             : "; MATERIAL NOT RESTORED" : ""));
    g_ground.changedMaterial = {};
    g_ground.bowls.clear();
    g_ground.active = false;
}

double ground_height(RC::Unreal::UObject* context, double x, double y) {
    TerrainHeightParams params{context, {x, y}, 0.f};
    g_ground.terrain->ProcessEvent(g_ground.height, &params);
    return params.result;
}

// --- Names in sight ------------------------------------------------------------
// The game has lists of the hubs, lifts and trails to name on each face of the resort. It
// shows those names even with a mountain in front. While the map is built, whatever is
// behind a mountain is left out of the lists. Names that go behind one while the camera
// moves are hidden as well; the game decides again which labels show each time it moves.
enum class LabelKind { Hub, Lift, Trail };
struct CheckedLabel {
    std::uint64_t handle = 0;
    RC::Unreal::UObject* widget = nullptr;
    LabelKind kind = LabelKind::Hub;
    Vector3D low{}, high{}; // a hub's box
    bool ticketOffice = false;
};
// Labels raised above their summit, and plain hub labels that make way for those.
std::unordered_set<std::uint64_t> g_raisedSummits, g_yieldingHubs;
std::vector<CheckedLabel> g_checkedLabels;
std::uintptr_t g_checkedMapWidget = 0;

// Terrain heights at the corners of a grid of squares. Each is asked from the game when it
// is first needed, and is 0 where the game has no terrain.
class HeightGrid {
public:
    explicit HeightGrid(double square) : m_square(square) {}
    double square() const { return m_square; }
    static std::int32_t floor_of(double v) {
        const auto whole = static_cast<std::int32_t>(v);
        return whole - (whole > v);
    }
    double corner(RC::Unreal::UObject* context, std::int32_t column, std::int32_t row) {
        const std::int32_t x = column >> kBits, y = row >> kBits;
        if (!m_tile || x != m_x || y != m_y) {
            if (m_tiles.size() >= kMostTiles) clear();
            auto& tile = m_tiles[(static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) |
                                 static_cast<std::uint32_t>(y)];
            if (!tile) {
                tile = std::make_unique<Tile>();
                tile->fill(kUnknown);
            }
            m_tile = tile.get();
            m_x = x;
            m_y = y;
        }
        constexpr std::int32_t kWithin = (1 << kBits) - 1;
        float& height = (*m_tile)[static_cast<std::size_t>(((row & kWithin) << kBits) | (column & kWithin))];
        if (height == kUnknown)
            height = static_cast<float>(ground_height(context, column * m_square, row * m_square));
        return height;
    }
    void clear() {
        m_tiles.clear();
        m_tile = nullptr;
    }

private:
    static constexpr int kBits = 5; // 32 by 32 corners in a tile
    static constexpr std::size_t kMostTiles = 4096;
    static constexpr float kUnknown = -1e30f;
    using Tile = std::array<float, std::size_t{1} << (2 * kBits)>;
    double m_square;
    std::unordered_map<std::uint64_t, std::unique_ptr<Tile>> m_tiles;
    Tile* m_tile = nullptr; // the last one used, often the next one too
    std::int32_t m_x = 0, m_y = 0;
};
HeightGrid g_terrainHeights(4000.0); // every 40 m
HeightGrid g_edgeHeights(500.0);     // every 5 m, only used where the terrain ends

// The exact height for finding where the terrain ends; 0 past the end.
double edge_height(RC::Unreal::UObject* context, double x, double y) {
    const double square = g_edgeHeights.square();
    return g_edgeHeights.corner(context, HeightGrid::floor_of(x / square), HeightGrid::floor_of(y / square));
}

// Terrain height between the corners of the coarse grid; nothing where the game has no terrain.
std::optional<double> coarse_height(RC::Unreal::UObject* context, double x, double y) {
    const double across = x / g_terrainHeights.square(), down = y / g_terrainHeights.square();
    const auto column = HeightGrid::floor_of(across), row = HeightGrid::floor_of(down);
    const double a = g_terrainHeights.corner(context, column, row);
    const double b = g_terrainHeights.corner(context, column + 1, row);
    const double c = g_terrainHeights.corner(context, column, row + 1);
    const double d = g_terrainHeights.corner(context, column + 1, row + 1);
    if (a == 0.0 || b == 0.0 || c == 0.0 || d == 0.0) return std::nullopt;
    const double u = across - column, v = down - row;
    return (a * (1 - u) + b * u) * (1 - v) + (c * (1 - u) + d * u) * v;
}

// Whether terrain rises more than `margin` above the line of sight to a place.
bool behind_terrain(RC::Unreal::UObject* context, const Vector3D& from, const Vector3D& to,
                    double margin) {
    constexpr double kStep = 3000.0; // look at the terrain every 30 m
    constexpr double kNear = 6000.0; // the place's own slope does not count
    const double dx = to.x - from.x, dy = to.y - from.y, dz = to.z - from.z;
    const double level = std::hypot(dx, dy);
    if (!std::isfinite(level) || level > 1e7) return false;
    for (double at = level - kNear; at > kStep; at -= kStep) {
        const double part = at / level;
        const auto height = coarse_height(context, from.x + dx * part, from.y + dy * part);
        if (height && *height > from.z + dz * part + margin) return true;
    }
    return false;
}

// Where the park trails are on the map now, and which of their points are in sight.
void update_park_sight(std::uintptr_t mapWidget) {
    if (g_parkRecords.empty() || (!hides_covered() && !g_farLimit.on) || !have_map_lines(mapWidget)) {
        g_parkLines.clear();
        g_parkLinesVersion = 0;
        return;
    }
    if (g_parkLinesVersion == g_mapLines.version) return;
    g_parkLinesVersion = g_mapLines.version;
    g_parkLines.clear();
    g_areasInSight.clear();
    for (const auto& line : lines_in_reach())
        if (g_parkRecords.count(line.index)) g_parkLines.push_back({line.points, line.visible});
    static bool logged = false;
    if (!logged && !g_parkLines.empty()) {
        logged = true;
        write_status("PARKS: " + std::to_string(g_parkRecords.size()) + " park trails, " +
                     std::to_string(g_parkLines.size()) + " drawn");
    }
}

constexpr double kRidgeMargin = 500.0; // 5 m, so that names do not flicker on a ridge
// Hubs count as seen from 20 m above the ground: their rooftops.
Vector3D rooftops(const Vector3D& ground) { return {ground.x, ground.y, ground.z + 2000.0}; }

// Whether at least `share` of some places can be seen, also if there are none.
bool enough_in_sight(RC::Unreal::UObject* context, const Vector3D& eye,
                     const std::vector<Vector3D>& places, double share) {
    const auto count = static_cast<double>(places.size());
    double seen = 0.0, most = count; // so far, and if all the others can be seen
    for (const auto& place : places) {
        if (behind_terrain(context, eye, place, 0.0)) most -= 1.0;
        else seen += 1.0;
        if (seen / count >= share) return true;
        if (most / count < share) return false;
    }
    return true;
}

// Whether at least `share` of a hub can be seen: both of its area, which often takes in
// a lot of open slope, and of its buildings.
bool hub_in_sight(RC::Unreal::UObject* context, const Vector3D& eye, const Vector3D& low,
                  const Vector3D& high, double share) {
    constexpr int kSide = 5;
    std::vector<Vector3D> places;
    for (int i = 0; i < kSide; ++i)
        for (int j = 0; j < kSide; ++j) {
            const double x = low.x + (high.x - low.x) * (i + 0.5) / kSide;
            const double y = low.y + (high.y - low.y) * (j + 0.5) / kSide;
            if (const auto ground = coarse_height(context, x, y)) places.push_back({x, y, *ground + 400.0});
        }
    if (!enough_in_sight(context, eye, places, share)) return false;
    places.clear();
    for (const auto& place : g_buildingPlaces)
        if (place.x >= low.x && place.x <= high.x && place.y >= low.y && place.y <= high.y)
            places.push_back({place.x, place.y, place.z + 500.0});
    return enough_in_sight(context, eye, places, share);
}

// A hub with a ticket office is a place with buildings all over it: about half of it has to
// be in sight. Others are small and count by their middle. `before`: it is hidden already,
// which makes a small difference so that a label does not flicker.
bool hub_covered(RC::Unreal::UObject* context, const Vector3D& eye, const Vector3D& centre,
                 const Vector3D& low, const Vector3D& high, bool ticketOffice, bool before) {
    if (ticketOffice) return !hub_in_sight(context, eye, low, high, before ? 0.60 : 0.50);
    return behind_terrain(context, eye, rooftops(centre), before ? 0.0 : kRidgeMargin);
}

// Whether at least `enough` of nine places spread along a line can be seen.
bool line_in_sight(RC::Unreal::UObject* context, const Vector3D& from,
                   const std::vector<Vector3D>& points, int enough) {
    constexpr int kPlaces = 9;
    std::vector<double> along(points.size(), 0.0);
    for (std::size_t i = 1; i < points.size(); ++i)
        along[i] = along[i - 1] + std::hypot(points[i].x - points[i - 1].x,
                                             points[i].y - points[i - 1].y);
    if (points.size() < 2 || !(along.back() > 0.0) || !std::isfinite(along.back())) return true;
    int seen = 0;
    std::size_t next = 1;
    for (int k = 0; k < kPlaces; ++k) {
        const double s = along.back() * (k + 0.5) / kPlaces;
        while (next + 1 < points.size() && along[next] < s) ++next;
        const auto &a = points[next - 1], &b = points[next];
        const double step = along[next] - along[next - 1];
        const double t = step > 0.0 ? (s - along[next - 1]) / step : 0.0;
        const Vector3D place{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t};
        if (!behind_terrain(context, from, place, kRidgeMargin) && ++seen >= enough) return true;
    }
    return false;
}

// A face's list of indices below `limit`; nothing if it is not what it should be.
std::optional<std::vector<std::int32_t>> read_face_list(const ArrayHeader& list, std::int32_t limit) {
    if (list.num < 0 || list.num > limit || list.max < list.num || (list.num && !list.data))
        return std::nullopt;
    std::vector<std::int32_t> result(static_cast<std::size_t>(list.num));
    if (list.num && !safe_copy(result.data(), reinterpret_cast<const void*>(list.data),
                               result.size() * sizeof(std::int32_t))) return std::nullopt;
    for (const auto index : result) if (index < 0 || index >= limit) return std::nullopt;
    return result;
}

// Logs what is behind a mountain when that changes.
struct SightReport {
    const char* title;
    std::string last, covered;
    int lines = 0;
    void begin() { covered.clear(); }
    void note(std::uintptr_t nameText) {
        if (!covered.empty()) covered += ", ";
        covered += ascii(text_at(nameText));
    }
    void end(std::int32_t face) {
        const std::string line = std::string(title) + ": face=" + std::to_string(face) +
            " behind_terrain=[" + covered + "]";
        if (line != last && lines++ < 40) write_status(line);
        last = line;
    }
};

void LabelsInSight::replace(List& list, std::uintptr_t address, const ArrayHeader& original) {
    list.original = original;
    list.address = address;
    const auto size = static_cast<std::int32_t>(list.indices.size());
    const ArrayHeader mine{size ? reinterpret_cast<std::uintptr_t>(list.indices.data()) : 0, size, size};
    std::memcpy(reinterpret_cast<void*>(address), &mine, sizeof(mine));
}

LabelsInSight::LabelsInSight(std::uintptr_t mapWidget, std::uintptr_t sourceContext) {
    constexpr std::size_t kFacesOffset = 0xA0, kCurrentFaceOffset = 0xB0, kFaceBytes = 96;
    constexpr std::size_t kFaceItemsOffset = 0x40, kFaceHubsOffset = 0x50;
    static SightReport hubReport{"HUBS"}, liftReport{"LIFTS"};
    g_terrainHeights.clear(); // the terrain may have changed
    g_edgeHeights.clear();
    const ArrayHeader faces = read_list(sourceContext ? sourceContext + kFacesOffset : 0, 64);
    std::int32_t face = -1;
    if (!hides_covered() || !g_faceListsKnown || !g_ground.terrain || !g_ground.height || !mapWidget ||
        !faces.num || !read_at(sourceContext + kCurrentFaceOffset, face) || face < 0 || face >= faces.num) return;
    const auto camera = map_camera(mapWidget);
    if (!camera) return;
    auto* context = reinterpret_cast<RC::Unreal::UObject*>(mapWidget);
    const auto faceAddress = faces.data + static_cast<std::uintptr_t>(face) * kFaceBytes;
    // The face's list of some records; false if it is not as expected.
    const auto read_listed = [&](const ArrayHeader& records, std::size_t offset, ArrayHeader& listed,
                                 std::set<std::int32_t>& before) {
        if (!records.num || !read_at(faceAddress + offset, listed)) return false;
        const auto indices = read_face_list(listed, records.num);
        if (!indices) return false;
        before = {indices->begin(), indices->end()};
        return true;
    };

    const ArrayHeader hubs = hub_records(sourceContext);
    ArrayHeader listedHubs{};
    std::set<std::int32_t> before;
    if (read_listed(hubs, kFaceHubsOffset, listedHubs, before)) {
        bool readable = true;
        hubReport.begin();
        for (const std::int32_t i : before) {
            const auto record = hub_record(hubs, i);
            Vector3D low{}, high{};
            readable = read_at(record + kHubBoxOffset, low) &&
                       read_at(record + kHubBoxOffset + sizeof(Vector3D), high);
            if (!readable) break;
            Vector3D place{(low.x + high.x) / 2, (low.y + high.y) / 2, 0.0};
            place.z = ground_height(context, place.x, place.y);
            if (hub_covered(context, camera->origin, place, low, high, has_ticket_office(record), false))
                hubReport.note(record + kHubNameOffset);
            else m_hubs.indices.push_back(i);
        }
        if (readable) {
            hubReport.end(face);
            replace(m_hubs, faceAddress + kFaceHubsOffset, listedHubs);
        }
    }

    // Trails and lifts share a list.
    const ArrayHeader items = source_records(sourceContext);
    ArrayHeader listedItems{};
    if (!read_listed(items, kFaceItemsOffset, listedItems, before)) return;
    liftReport.begin();
    for (const std::int32_t i : before) {
        const auto record = source_record(items, i);
        std::uint8_t shape = 0xFF; // 0 = trail or bowl, 1 = lift
        std::vector<Vector3D> path;
        if (read_at(record, shape) && shape <= 1) path = record_points(record);
        const bool lift = shape == 1;
        const bool seen = path.size() < 2 || line_in_sight(context, camera->origin, path, lift ? 2 : 1);
        if (seen) m_items.indices.push_back(i);
        if (lift && !seen) liftReport.note(record + kSourceRecordNameOffset);
    }
    liftReport.end(face);
    replace(m_items, faceAddress + kFaceItemsOffset, listedItems);
}

LabelsInSight::~LabelsInSight() {
    for (const auto* list : {&m_items, &m_hubs})
        if (list->address)
            std::memcpy(reinterpret_cast<void*>(list->address), &list->original, sizeof(list->original));
}

// Collects the labels of a map that was just built which may have to be hidden.
void find_checked_labels(std::uintptr_t mapWidget, std::uintptr_t sourceContext) {
    g_checkedLabels.clear();
    g_coveredLabels.clear();
    g_checkedMapWidget = mapWidget;
    std::vector<PlacedLabel> placed;
    auto* canvas = label_canvas(mapWidget);
    if ((!hides_covered() && g_raisedSummits.empty() && map_left_alone()) || !g_along.ready ||
        !g_ground.terrain || !g_ground.height || !canvas || !read_placed_labels(mapWidget, placed)) return;
    const ArrayHeader items = source_records(sourceContext), hubs = hub_records(sourceContext);
    const auto children = canvas_children(canvas);
    for (const auto& item : placed) {
        LabelKind kind = LabelKind::Hub;
        if (item.category == kLineLabel) {
            std::uint8_t shape = 0xFF;
            if (item.index < 0 || item.index >= items.num ||
                !read_at(source_record(items, item.index), shape) || shape > 1) continue;
            kind = shape == 1 ? LabelKind::Lift : LabelKind::Trail;
        } else if (item.category != kHubLabel) {
            continue;
        }
        const auto child = children.find(static_cast<std::uint32_t>(item.handle));
        if (child == children.end()) continue;
        CheckedLabel label{item.handle, child->second, kind};
        if (kind == LabelKind::Hub && item.index >= 0 && item.index < hubs.num) {
            const auto hub = hub_record(hubs, item.index);
            label.ticketOffice = read_at(hub + kHubBoxOffset, label.low) &&
                                 read_at(hub + kHubBoxOffset + sizeof(Vector3D), label.high) &&
                                 has_ticket_office(hub);
        }
        g_checkedLabels.push_back(label);
    }
}

// The labels to check that the game still lists, so that their widgets exist.
struct ListedLabel { PlacedLabel item; const CheckedLabel* label; };
std::vector<ListedLabel> listed_checked_labels(std::uintptr_t mapWidget) {
    std::vector<ListedLabel> result;
    std::vector<PlacedLabel> placed;
    if (g_checkedLabels.empty() || mapWidget != g_checkedMapWidget ||
        !read_placed_labels(mapWidget, placed)) return result;
    std::unordered_map<std::uint64_t, const CheckedLabel*> known;
    for (const auto& label : g_checkedLabels) known[label.handle] = &label;
    for (const auto& item : placed)
        if (const auto found = known.find(item.handle); found != known.end())
            result.push_back({item, found->second});
    return result;
}

// Hides hubs behind terrain, and names whose line is (almost) all behind terrain. Names
// along lines are placed after this, around the labels that are left.
void hide_covered_labels(std::uintptr_t mapWidget, const Vector3D& eye) {
    constexpr double kEnough = 0.1; // part of a line that has to be in sight
    const auto labels = listed_checked_labels(mapWidget);
    if (labels.empty()) return;
    auto* context = reinterpret_cast<RC::Unreal::UObject*>(mapWidget);
    std::unordered_map<std::int32_t, std::pair<double, double>> lengths; // in sight, in all
    if (have_map_lines(mapWidget)) {
        for (const auto* source : {&lines_in_reach(), &bowls_in_reach()})
            for (const auto& stroke : *source) {
                if (stroke.points.empty()) continue;
                auto& [seen, all] = lengths[stroke.index];
                for (std::size_t i = 1; i < stroke.points.size(); ++i) {
                    const double length = distance(stroke.points[i - 1], stroke.points[i]);
                    all += length;
                    if (stroke.visible[i - 1] && stroke.visible[i]) seen += length;
                }
            }
    }
    std::vector<LabelBox> summits; // the raised labels in sight
    const auto show_or_hide = [&](const PlacedLabel& item, const CheckedLabel& label) {
        bool covered = label.kind == LabelKind::Hub &&
                       g_farLimit.shown(item.anchor.x, item.anchor.y) < 0.5;
        if (covered || (!hides_covered() && (!g_farLimit.on || label.kind == LabelKind::Hub))) {
            // It only has to make room for the summits.
        } else if (label.kind == LabelKind::Hub) {
            const bool before = g_coveredLabels.count(item.handle) != 0;
            covered = hub_covered(context, eye, item.anchor, label.low, label.high, label.ticketOffice, before);
        } else if (const auto line = lengths.find(item.index); line != lengths.end()) {
            covered = line->second.first < line->second.second * kEnough;
        }
        if (!covered && g_raisedSummits.count(item.handle)) summits.push_back(item.box);
        if (!covered && g_yieldingHubs.count(item.handle))
            covered = std::any_of(summits.begin(), summits.end(),
                                  [&](const LabelBox& box) { return overlap(box, item.box); });
        if (covered) {
            g_coveredLabels.insert(item.handle);
            set_widget_visibility(label.widget, kHidden);
        } else {
            g_coveredLabels.erase(item.handle);
        }
    };
    for (const bool yielding : {false, true}) // the summits first
        for (const auto& [item, label] : labels)
            if ((g_yieldingHubs.count(item.handle) != 0) == yielding) show_or_hide(item, *label);
}

// A name that was not put along its line stays at the game's place for it. This hides it if
// that place is behind terrain, or under the label of a summit.
void hide_covered_places(std::uintptr_t mapWidget, const Vector3D& eye) {
    const auto labels = listed_checked_labels(mapWidget);
    std::vector<LabelBox> summits;
    for (const auto& [item, label] : labels)
        if (g_raisedSummits.count(item.handle) && !g_coveredLabels.count(item.handle))
            summits.push_back(item.box);
    auto* context = reinterpret_cast<RC::Unreal::UObject*>(mapWidget);
    for (const auto& [item, label] : labels) {
        if (label->kind == LabelKind::Hub || g_nameGaps.count(item.index) ||
            g_coveredLabels.count(item.handle)) continue;
        const bool underSummit = std::any_of(summits.begin(), summits.end(),
            [&, &box = item.box](const LabelBox& summit) { return overlap(box, summit); });
        if (underSummit || g_farLimit.shown(item.anchor.x, item.anchor.y) < 0.5 ||
            (hides_covered() && behind_terrain(context, eye, item.anchor, kRidgeMargin)))
            set_widget_visibility(label->widget, kHidden);
    }
}

// --- Slopes that face away ------------------------------------------------------
// From high up you look over a ridge at the slope behind it. The trails there are in sight,
// but so flattened that they run together and seem to belong to the near side. So a trail
// fades where the ground falls away from the camera and is seen at a narrow angle. Lifts
// keep their strength.
struct GroundPoint { Vector3D place{}; double slopeX = 0.0, slopeY = 0.0; };
struct TrailGround { std::size_t points = 0; Vector3D first{}, last{}; std::vector<GroundPoint> line; };
std::unordered_map<std::int32_t, TrailGround> g_trailGround; // by source-record index
std::vector<Vector3D> g_resortPoints; // spread over all trails and lifts
struct { std::optional<MapCamera> camera; double distance = 0.0; } g_furthestPoint; // of those, from a camera
std::unordered_map<std::int32_t, std::vector<Vector3D>> g_itemLines; // a point every 25 m at most

// Before the map is built: where its trails and lifts are, and the slope of the ground along
// every trail.
void read_resort_ground(std::uintptr_t mapWidget, std::uintptr_t sourceContext) {
    constexpr double kStep = 2500.0, kReach = 6000.0; // a point every 25 m, slopes over 120 m
    g_resortPoints.clear();
    g_furthestPoint = {};
    g_itemLines.clear();
    const ArrayHeader items = source_records(sourceContext);
    if (map_left_alone() || !g_ground.terrain || !g_ground.height || !mapWidget || !items.num)
        return g_trailGround.clear();
    auto* context = reinterpret_cast<RC::Unreal::UObject*>(mapWidget);
    std::unordered_map<std::int32_t, TrailGround> result;
    for (std::int32_t i = 0; i < items.num; ++i) {
        const auto record = source_record(items, i);
        std::uint8_t shape = 0xFF, ringed = 0;
        if (!read_at(record, shape) || shape > 1 || !read_at(record + kSourceRecordRingOffset, ringed)) continue;
        const auto line = record_points(record);
        if (line.size() < 2) continue;
        for (std::size_t k = 0; k < line.size(); k += 8) g_resortPoints.push_back(line[k]);
        g_resortPoints.push_back(line.back());
        auto& along = g_itemLines[i];
        for (std::size_t k = 0; k < line.size(); ++k) {
            const auto &a = line[k], &b = line[(k + 1) % line.size()];
            along.push_back(a);
            if (k + 1 == line.size() && !ringed) break;
            const int parts = std::clamp(static_cast<int>(std::hypot(b.x - a.x, b.y - a.y) / kStep) + 1, 1, 400);
            for (int n = 1; n < parts; ++n) {
                const double t = static_cast<double>(n) / parts;
                along.push_back({a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t});
            }
        }
        if (shape != 0 || ringed || index_is_replaced_bowl(i)) continue;
        TrailGround trail;
        if (const auto known = g_trailGround.find(i); known != g_trailGround.end() &&
            known->second.points == line.size() && known->second.first == line.front() &&
            known->second.last == line.back()) {
            result[i] = std::move(known->second);
            continue;
        }
        trail.points = line.size();
        trail.first = line.front();
        trail.last = line.back();
        for (std::size_t k = 0; k < line.size(); ++k) {
            const auto& p = line[k];
            if (!trail.line.empty() && k + 1 < line.size() &&
                std::hypot(p.x - trail.line.back().place.x, p.y - trail.line.back().place.y) < kStep) continue;
            const auto east = coarse_height(context, p.x + kReach, p.y), west = coarse_height(context, p.x - kReach, p.y);
            const auto north = coarse_height(context, p.x, p.y + kReach), south = coarse_height(context, p.x, p.y - kReach);
            GroundPoint point{p, 0.0, 0.0};
            if (east && west) point.slopeX = (*east - *west) / (2 * kReach);
            if (north && south) point.slopeY = (*north - *south) / (2 * kReach);
            trail.line.push_back(point);
        }
        result[i] = std::move(trail);
    }
    g_trailGround = std::move(result);
}

// 0 for ground that faces the camera or is seen well, up to 1.
double turned_away(const GroundPoint& ground, const Vector3D& eye) {
    const auto smooth = [](double from, double to, double v) {
        const double t = std::clamp((v - from) / (to - from), 0.0, 1.0);
        return t * t * (3.0 - 2.0 * t);
    };
    const double dx = eye.x - ground.place.x, dy = eye.y - ground.place.y, dz = eye.z - ground.place.z;
    const double level = std::sqrt(dx * dx + dy * dy), apart = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!(level > 1.0)) return 0.0;
    // How steeply the ground rises towards the camera: that is, falls away from it.
    const double away = (ground.slopeX * dx + ground.slopeY * dy) / level;
    // The sine of the angle at which the ground is seen.
    const double seen = (dz - ground.slopeX * dx - ground.slopeY * dy) /
                        (apart * std::sqrt(1.0 + ground.slopeX * ground.slopeX + ground.slopeY * ground.slopeY));
    return smooth(0.07, 0.25, away) * (1.0 - smooth(0.20, 0.50, seen));
}

// --- Distance slider --------------------------------------------------------------
// A slider in the top right corner of the map, made with the engine's own widgets and
// the look of the legend. Moving it left hides the map's features from the far side of
// the resort forwards.
struct DistanceSlider {
    bool clicks = false;      // the map lets it have the mouse
    std::uintptr_t map = 0;
    GroundObject panel;
    RC::Unreal::UObject *slider = nullptr, *text = nullptr; // inside the panel
    RC::Unreal::UObject *sun = nullptr, *sunText = nullptr; // the button, if there is one
    RC::Unreal::UObject *hide = nullptr, *hideText = nullptr; // the "Hide UI" button, likewise
    bool hideClicked = false; // changes with every click
    bool sunShown = true;
    bool afternoon = false;   // the sun of the Painted look; kept until the game is closed
    float value = 1.f;        // 1 = everything
    int idleTicks = 1000, tries = 0;
    bool collapsed = false;
} g_slider;

RC::Unreal::UObject* distance_slider_panel(std::uintptr_t mapWidget) {
    return mapWidget == g_slider.map && ground_object_alive(g_slider.panel) ? g_slider.panel.object : nullptr;
}

using MapMousePressFn = std::uintptr_t(__fastcall*)(std::uintptr_t mapWidget, std::uintptr_t reply,
                                                    std::uintptr_t geometry, std::uintptr_t event);
MapMousePressFn g_originalMapMousePress = nullptr;

// Runs before the widgets on the map get a click. With this byte off the map passes it on.
std::uintptr_t __fastcall hooked_map_mouse_press(std::uintptr_t mapWidget, std::uintptr_t reply,
                                                 std::uintptr_t geometry, std::uintptr_t event) {
    static auto* isHovered = find_function(L"/Script/UMG.Widget:IsHovered", 1);
    std::uint8_t hovered = 0, takes = 0;
    if (isHovered && mapWidget == g_slider.map && !g_slider.collapsed && ground_object_alive(g_slider.panel))
        g_slider.panel.object->ProcessEvent(isHovered, &hovered);
    if (!hovered || !read_at(mapWidget + 0x530, takes) || takes != 1)
        return g_originalMapMousePress(mapWidget, reply, geometry, event);
    auto* flag = reinterpret_cast<std::uint8_t*>(mapWidget + 0x530);
    *flag = 0;
    const auto result = g_originalMapMousePress(mapWidget, reply, geometry, event);
    *flag = 1;
    return result;
}

// A plain round shape in the map's dark colour for one part of a widget's style.
// False if the engine's types are not as expected.
bool shape_style(std::byte* style, RC::Unreal::UStruct* styleType, const wchar_t* name, float side, float strength) {
    auto* brushType = find_object<RC::Unreal::UStruct>(L"/Script/SlateCore.SlateBrush");
    if (!style || !styleType || !brushType) return false;
    auto* size = brushType->GetPropertyByNameInChain(STR("ImageSize"));
    auto* resource = brushType->GetPropertyByNameInChain(STR("ResourceName"));
    auto* property = styleType->GetPropertyByNameInChain(name);
    if (!size || size->GetSize() != 8 || !resource || resource->GetSize() != 8 ||
        !property || static_cast<std::size_t>(property->GetSize()) != g_layout.brushSize) return false;
    auto* brush = style + property->GetOffset_Internal();
    const std::array<float, 2> image{side, side};
    const LinearColorParam tint{g_darkColor[0], g_darkColor[1], g_darkColor[2], strength};
    const float none = 0.f;
    brush[g_layout.brushDrawAs] = std::byte{4}; // a rounded box
    std::memcpy(brush + size->GetOffset_Internal(), &image, sizeof(image));
    std::memset(brush + resource->GetOffset_Internal(), 0, 8); // no picture
    std::memcpy(brush + g_layout.brushTintColor, &tint, sizeof(tint));
    brush[g_layout.brushTintRule] = std::byte{0};
    std::memcpy(brush + g_layout.brushOutlineWidth, &none, sizeof(none));
    for (std::size_t i = 0; i < 4; ++i) {
        const double wide = side / 2;
        const float narrow = side / 2;
        if (g_layout.brushCornerRadiiSize == 32)
            std::memcpy(brush + g_layout.brushCornerRadii + i * 8, &wide, 8);
        else if (g_layout.brushCornerRadiiSize == 16)
            std::memcpy(brush + g_layout.brushCornerRadii + i * 4, &narrow, 4);
    }
    return true;
}

// Only values of a new widget that has not been drawn yet are changed, here and below.
void style_slider(RC::Unreal::UObject* slider) {
    auto* style = slider->GetValuePtrByPropertyNameInChain<std::byte>(STR("WidgetStyle"));
    auto* styleType = find_object<RC::Unreal::UStruct>(L"/Script/SlateCore.SliderStyle");
    auto* thickness = styleType ? styleType->GetPropertyByNameInChain(STR("BarThickness")) : nullptr;
    if (!style || !thickness || thickness->GetSize() != 4) return;
    for (const wchar_t* name : {STR("NormalBarImage"), STR("HoveredBarImage")})
        shape_style(style, styleType, name, 4.f, 0.35f);
    for (const wchar_t* name : {STR("NormalThumbImage"), STR("HoveredThumbImage")})
        shape_style(style, styleType, name, 16.f, 1.f);
    const float bar = 4.f;
    std::memcpy(style + thickness->GetOffset_Internal(), &bar, sizeof(bar));
}

std::wstring slider_caption() {
    return g_slider.value >= 1.f ? std::wstring(L"Distance shown: All")
        : L"Distance shown: " + std::to_wstring(static_cast<int>(std::lround(g_slider.value * 100.f))) + L"%";
}

const wchar_t* sun_caption() { return g_slider.afternoon ? L"Sun: Afternoon" : L"Sun: Morning"; }

// Clicking this widget will not take the keyboard away from the map.
void leave_keyboard(RC::Unreal::UObject* widget) {
    if (auto* focus = find_flag(widget->GetClassPrivate(), L"IsFocusable"))
        focus->SetPropertyValueInContainer(widget, false);
}

// A button in a box of the slider's panel. It is a tick box that looks like a button, as
// that remembers being clicked. The map works without it, so nothing is lost if it cannot
// be made. Returns the button and its slot.
std::pair<RC::Unreal::UObject*, RC::Unreal::UObject*> add_map_button(
    RC::Unreal::UObject* box, RC::Unreal::UObject* like, const std::vector<std::byte>& font,
    const wchar_t* caption, bool checked) {
    auto* styleType = find_object<RC::Unreal::UStruct>(L"/Script/SlateCore.CheckBoxStyle");
    auto* kind = styleType ? styleType->GetPropertyByNameInChain(STR("CheckBoxType")) : nullptr;
    auto* inside = styleType ? styleType->GetPropertyByNameInChain(STR("Padding")) : nullptr;
    auto* setChecked = find_function(L"/Script/UMG.CheckBox:SetIsChecked", 1);
    if (!kind || kind->GetSize() != 1 || !inside || inside->GetSize() != sizeof(MarginParam) || !setChecked ||
        !find_function(L"/Script/UMG.CheckBox:IsChecked", 1)) return {};
    auto* button = create_widget(find_class(L"/Script/UMG.CheckBox"), box);
    auto* style = button ? button->GetValuePtrByPropertyNameInChain<std::byte>(STR("WidgetStyle")) : nullptr;
    auto* across = button ? button->GetValuePtrByPropertyNameInChain<std::uint8_t>(STR("HorizontalAlignment")) : nullptr;
    if (!style || !across) return {};
    const std::pair<const wchar_t*, float> looks[] = {
        {STR("UncheckedImage"), 1.f}, {STR("UncheckedHoveredImage"), 0.85f}, {STR("UncheckedPressedImage"), 0.7f},
        {STR("CheckedImage"), 1.f}, {STR("CheckedHoveredImage"), 0.85f}, {STR("CheckedPressedImage"), 0.7f}};
    for (const auto& [name, strength] : looks)
        if (!shape_style(style, styleType, name, 8.f, strength)) return {};
    const MarginParam room{8.f, 2.f, 8.f, 2.f};
    std::memcpy(style + inside->GetOffset_Internal(), &room, sizeof(room));
    style[kind->GetOffset_Internal()] = std::byte{1}; // looks like a button, not like a tick box
    *across = kAlignCentre;
    leave_keyboard(button);
    button->ProcessEvent(setChecked, &checked);

    if (!add_text(button, like, font, font_height(font), 1.f, caption)) return {};
    auto* text = child_at(button, 0);
    const auto* colour = text ? text->GetValuePtrByPropertyNameInChain<void>(STR("ColorAndOpacity")) : nullptr;
    SlateColorParam tint{};
    if (!colour || !safe_copy(&tint, colour, sizeof(tint))) return {};
    tint.r = g_lightColor[0]; tint.g = g_lightColor[1]; tint.b = g_lightColor[2]; tint.a = 1.f;
    text->ProcessEvent(g_setColorFn, &tint);
    auto* slot = add_child(box, button);
    return slot ? std::pair{button, slot} : std::pair<RC::Unreal::UObject*, RC::Unreal::UObject*>{};
}

void space_above(RC::Unreal::UObject* slot) {
    static auto* setPadding = find_function(L"/Script/UMG.VerticalBoxSlot:SetPadding", sizeof(MarginParam));
    MarginParam above{0.f, 6.f, 0.f, 0.f};
    if (setPadding) slot->ProcessEvent(setPadding, &above);
}

// Changes the sun of the Painted look between morning and afternoon.
RC::Unreal::UObject* add_sun_button(RC::Unreal::UObject* column, RC::Unreal::UObject* like,
                                    const std::vector<std::byte>& font) {
    const auto [button, slot] = add_map_button(column, like, font, sun_caption(), g_slider.afternoon);
    if (slot) space_above(slot);
    return button;
}

// The first border with a text in it, such as the game's picture of a key.
RC::Unreal::UObject* find_plaque(RC::Unreal::UObject* widget, int depth = 0) {
    if (!widget || depth > 6 || !widget->IsA(g_panelWidgetClass)) return nullptr;
    if (widget->IsA(g_borderClass) && find_text(widget, false)) return widget;
    for (auto* child : children_of(widget))
        if (auto* found = find_plaque(child, depth + 1)) return found;
    return nullptr;
}

std::wstring hide_caption(int stage);

// "Hide UI" and a picture of its key, H, like the game's Q / E in the legend.
RC::Unreal::UObject* add_hide_button(RC::Unreal::UObject* column, RC::Unreal::UObject* like,
                                     const std::vector<std::byte>& font, RC::Unreal::UObject* keyHint) {
    auto* row = create_widget(g_info.rowClass, column);
    if (!row) return nullptr;
    const auto [button, slot] = add_map_button(row, like, font, hide_caption(0).c_str(), false);
    if (!button) return nullptr;
    take_rest_of_row(slot);
    place_in_row(slot, 0.f);

    auto* original = find_plaque(keyHint);
    auto* originalText = find_text(original, false);
    std::vector<std::byte> look, keyFont;
    RC::Unreal::UObject* keySlot = nullptr;
    if (copy_background(original, look) && copy_text_font(originalText, keyFont)) {
        auto* key = create_widget(g_borderClass, row);
        if (!key) return nullptr;
        key->ProcessEvent(g_borderSetBrushFn, look.data());
        const auto* from = original->GetValuePtrByPropertyNameInChain<LinearColorParam>(STR("BrushColor"));
        auto* to = key->GetValuePtrByPropertyNameInChain<LinearColorParam>(STR("BrushColor"));
        if (from && to) *to = *from; // not drawn yet
        MarginParam padding{8.f, 2.f, 8.f, 2.f};
        if (const auto* own = original->GetValuePtrByPropertyNameInChain<MarginParam>(STR("Padding"))) padding = *own;
        key->ProcessEvent(g_borderSetPaddingFn, &padding);
        const float height = font_height(keyFont);
        if (!add_text(key, originalText, keyFont, height, 1.f, L"H")) return nullptr;
        keySlot = add_child(row, key);
    } else {
        write_status("WARNING: The game's picture of a key was not found; H is shown as text.");
        keySlot = add_text(row, like, font, font_height(font), 1.f, L"H");
    }
    if (!keySlot) return nullptr;
    place_in_row(keySlot, 8.f);
    auto* rowSlot = add_child(column, row);
    if (!rowSlot) return nullptr;
    space_above(rowSlot);
    return button;
}

constexpr double kSliderPanelWidth = 220.0; // for "Show UI (4 of 4)" and its key

// The stages count like the legend's "West face (4 of 4)": 1 is with everything there.
std::wstring hide_caption(int stage) {
    return (stage == 3 ? L"Show UI (" : L"Hide UI (") + std::to_wstring(stage + 1) + L" of 4)";
}

double slider_panel_height() {
    return 54.0 + (g_slider.sun && g_slider.sunShown ? 34.0 : 0.0) + (g_slider.hide ? 34.0 : 0.0);
}

// The button is only for the Painted look, which has a sun of its own.
void update_sun_button() {
    static auto* isChecked = find_function(L"/Script/UMG.CheckBox:IsChecked", 1);
    static auto* size = find_function(L"/Script/UMG.CanvasPanelSlot:SetSize", 16);
    if (!g_slider.sun || !isChecked || !size) return;
    if (const bool show = g_mapLook == 2; show != g_slider.sunShown) {
        auto* slot = canvas_slot_of(g_slider.panel.object);
        if (!slot) return;
        g_slider.sunShown = show;
        Vector2D area{kSliderPanelWidth, slider_panel_height()};
        slot->ProcessEvent(size, &area);
        set_widget_visibility(g_slider.sun, show ? std::uint8_t{0} : kCollapsed);
    }
    if (!g_slider.sunShown) return;
    bool checked = g_slider.afternoon;
    g_slider.sun->ProcessEvent(isChecked, &checked);
    if (checked == g_slider.afternoon) return;
    g_slider.afternoon = checked;
    if (g_slider.sunText) set_text(g_slider.sunText, sun_caption());
}

// A panel for the top right corner of the map that looks like the legend, with a column for
// what goes in it.
struct CornerPanel {
    RC::Unreal::UObject *canvas = nullptr, *panel = nullptr, *column = nullptr;
    RC::Unreal::UObject* like = nullptr; // a text in the legend, for the look of others
    std::vector<std::byte> font;         // of that text
};
constexpr double kCornerEdge = 24.0; // from the edges of the screen

// False if the map or its legend are not ready for it.
bool make_corner_panel(std::uintptr_t mapWidget, CornerPanel& corner) {
    corner.canvas = map_part(mapWidget, STR("RootCanvas"));
    corner.like = find_text(map_part(mapWidget, STR("LegendStats")), false);
    auto* legend = map_part(mapWidget, STR("LegendPanel"));
    std::vector<std::byte> look;
    if (!g_info.textReady || !corner.canvas || !corner.canvas->IsA(g_panelWidgetClass) || !legend ||
        !legend->IsA(g_borderClass) || !copy_background(legend, look) ||
        !copy_text_font(corner.like, corner.font)) return false;
    corner.panel = create_widget(g_borderClass, reinterpret_cast<RC::Unreal::UObject*>(mapWidget));
    corner.column = create_widget(g_info.columnClass, corner.panel);
    if (!corner.column) return false;
    MarginParam padding{10.f, 6.f, 10.f, 6.f};
    corner.panel->ProcessEvent(g_borderSetBrushFn, look.data());
    corner.panel->ProcessEvent(g_borderSetPaddingFn, &padding);
    return true;
}

// Puts it on the map once it is filled. Returns its slot; null if it fails.
RC::Unreal::UObject* add_corner_panel(const CornerPanel& corner) {
    static auto* anchors = find_function(L"/Script/UMG.CanvasPanelSlot:SetAnchors", 32);
    static auto* alignment = find_function(L"/Script/UMG.CanvasPanelSlot:SetAlignment", 16);
    if (!anchors || !alignment || !set_content(corner.panel, corner.column)) return nullptr;
    auto* slot = add_child(corner.canvas, corner.panel);
    if (!slot || !slot->IsA(g_canvasSlotClass)) return nullptr;
    std::array<double, 4> topRight{1.0, 0.0, 1.0, 0.0};
    Vector2D by{1.0, 0.0}, position{-kCornerEdge, kCornerEdge};
    std::int32_t above = 5;
    slot->ProcessEvent(anchors, topRight.data());
    slot->ProcessEvent(alignment, &by);
    slot->ProcessEvent(g_along.setPosition, &position);
    slot->ProcessEvent(g_canvasSlotSetZOrderFn, &above);
    return slot;
}

bool create_distance_slider(std::uintptr_t mapWidget) {
    auto* setValue = find_function(L"/Script/UMG.Slider:SetValue", 4);
    auto* setLeast = find_function(L"/Script/UMG.Slider:SetMinValue", 4);
    auto* size = find_function(L"/Script/UMG.CanvasPanelSlot:SetSize", 16);
    CornerPanel corner;
    if (!setValue || !setLeast || !size || !make_corner_panel(mapWidget, corner)) return false;
    auto* column = corner.column;
    auto* slider = create_widget(find_class(L"/Script/UMG.Slider"), column);
    if (!slider) return false;
    g_slider.value = 1.f;
    if (!add_text(column, corner.like, corner.font, font_height(corner.font), 1.f, slider_caption())) return false;
    style_slider(slider);
    leave_keyboard(slider);
    float least = 0.05f, all = 1.f;
    slider->ProcessEvent(setLeast, &least);
    slider->ProcessEvent(setValue, &all);
    if (!add_child(column, slider)) return false;
    auto* sun = add_sun_button(column, corner.like, corner.font);
    if (!sun) write_status("WARNING: The sun button could not be added to the map.");
    auto* hide = add_hide_button(column, corner.like, corner.font, map_part(mapWidget, STR("KbmFaceHint")));
    if (!hide) write_status("WARNING: The Hide UI button could not be added to the map.");
    g_slider.sun = sun;
    g_slider.sunText = child_at(sun, 0);
    g_slider.sunShown = true;
    g_slider.hide = hide;
    g_slider.hideText = child_at(hide, 0);
    g_slider.hideClicked = false;
    auto* slot = add_corner_panel(corner);
    if (!slot) return false;
    Vector2D area{kSliderPanelWidth, slider_panel_height()};
    slot->ProcessEvent(size, &area);
    g_slider.map = mapWidget;
    g_slider.panel = ground_object(corner.panel);
    g_slider.slider = slider;
    g_slider.text = child_at(column, 0);
    g_slider.collapsed = false;
    write_status("SLIDER: added to the map");
    return true;
}

// Every frame while the map is open. True if the limit has to be worked out again.
bool update_distance_slider(std::uintptr_t mapWidget) {
    static auto* getValue = find_function(L"/Script/UMG.Slider:GetValue", 4);
    static auto* setValue = find_function(L"/Script/UMG.Slider:SetValue", 4);
    const bool opened = g_slider.idleTicks >= 11;
    g_slider.idleTicks = 0;
    const float before = g_slider.value;
    const bool exists = mapWidget == g_slider.map && ground_object_alive(g_slider.panel);
    if (map_left_alone() || !g_slider.clicks || !getValue || !setValue) {
        if (exists && !g_slider.collapsed) {
            set_widget_visibility(g_slider.panel.object, kCollapsed);
            g_slider.collapsed = true;
        }
        g_slider.value = 1.f;
        return before != 1.f;
    }
    if (!exists) {
        g_slider.value = 1.f;
        if (mapWidget != g_slider.map) g_slider.tries = 0;
        g_slider.map = mapWidget;
        g_slider.panel = {};
        if (g_slider.tries < 200 && !create_distance_slider(mapWidget) && ++g_slider.tries == 200)
            write_status("WARNING: The distance slider could not be added to the map.");
        return before != 1.f;
    }
    if (g_slider.collapsed) {
        set_widget_visibility(g_slider.panel.object, 0); // visible, and takes the mouse
        g_slider.collapsed = false;
    }
    update_sun_button();
    float value = 1.f;
    if (opened || g_slider.value > 1.f) g_slider.slider->ProcessEvent(setValue, &value); // start with everything
    g_slider.slider->ProcessEvent(getValue, &value);
    if (!std::isfinite(value) || value > 0.99f) value = 1.f;
    value = std::round(std::max(value, 0.05f) * 200.f) / 200.f;
    if (value == g_slider.value) return false;
    g_slider.value = value;
    if (g_slider.text) set_text(g_slider.text, slider_caption());
    return true;
}

// H, the game's own key for hiding its interface, does nothing on the map. Here it, or a
// button below the slider, hides more of the map's panels each time for a clean picture.
struct CleanView {
    std::uintptr_t map = 0;
    int stage = 0; // 1: only the title and a plainer legend, 2: no panels, 3: no names either
    bool keyDown = false, namesFaded = false, atCorner = false;
    std::unordered_map<RC::Unreal::UObject*, std::uint8_t> hidden; // with their own visibility
    std::wstring face, shortFace; // the legend's "West face (4 of 4)", and without the number
} g_cleanView;

// Legend rows the mouse must not find. The game looks for it where a row was last drawn,
// even if the row is hidden since, but passes over a row whose weak pointer is empty.
struct HiddenRow { std::uint64_t pointer; RC::Unreal::UObject* widget; };
std::unordered_map<std::int32_t, HiddenRow> g_hiddenRows; // by position in the game's list
void forget_hidden_rows() { g_hiddenRows.clear(); }       // the game has made new ones

// Puts this mod's rows beside those of the game that they go with: how trails are drawn,
// then areas, then waiting times. Only the widgets move; the game's list keeps its order.
void order_legend_rows(std::uintptr_t mapWidget, std::int32_t gameRows, const std::vector<LegendSample>& own) {
    static auto* setPadding = find_function(L"/Script/UMG.VerticalBoxSlot:SetPadding", sizeof(MarginParam));
    static auto* setAcross = find_function(L"/Script/UMG.VerticalBoxSlot:SetHorizontalAlignment", 1);
    static auto* setDown = find_function(L"/Script/UMG.VerticalBoxSlot:SetVerticalAlignment", 1);
    const ArrayHeader records = legend_rows(mapWidget);
    auto* list = legend_row_list(mapWidget, records);
    if (map_left_alone() || own.empty() || !setPadding || !setAcross || !setDown || !g_info.addChild || !list ||
        records.num < gameRows || child_count(list) != gameRows + static_cast<std::int32_t>(own.size())) return;
    std::vector<std::pair<int, RC::Unreal::UObject*>> rows; // place, row
    for (std::int32_t i = 0; i < gameRows; ++i) {
        std::uint8_t kind = 0xFF;
        auto* row = child_at(list, i);
        if (!row || !read_at(records.data + static_cast<std::size_t>(i) * kLegendRowBytes + 8, kind)) return;
        if (kind > kClosedRow) rows.emplace_back(kind == kTerrainParkRow ? 1 : 3, row);
    }
    for (std::size_t i = 0; i < own.size(); ++i) {
        auto* row = child_at(list, gameRows + static_cast<std::int32_t>(i));
        if (!row) return;
        rows.emplace_back(own[i] == LegendSample::Bowl ? 2 : 0, row);
    }
    std::stable_sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [place, row] : rows) {
        MarginParam padding{};
        std::uint8_t across = 0, down = 0;
        bool known = false;
        if (auto* slot = slot_of(row)) {
            const auto* oldPadding = slot->GetValuePtrByPropertyNameInChain<MarginParam>(STR("Padding"));
            const auto* oldAcross = slot->GetValuePtrByPropertyNameInChain<std::uint8_t>(STR("HorizontalAlignment"));
            const auto* oldDown = slot->GetValuePtrByPropertyNameInChain<std::uint8_t>(STR("VerticalAlignment"));
            if (oldPadding && oldAcross && oldDown) {
                padding = *oldPadding; across = *oldAcross; down = *oldDown;
                known = true;
            }
        }
        auto* slot = add_child(list, row); // takes it from where it was to the end
        if (!slot || !known) continue;
        slot->ProcessEvent(setPadding, &padding);
        slot->ProcessEvent(setAcross, &across);
        slot->ProcessEvent(setDown, &down);
    }
}

bool clean_view_hides_names() { return g_cleanView.namesFaded; }
bool game_has_focus();

// Whether the mouse is on the slider's panel, or where it would be.
bool mouse_at_corner(std::uintptr_t mapWidget) {
    constexpr double kAround = 60.0;
    POINT mouse{};
    RECT area{};
    const HWND window = GetForegroundWindow();
    const auto screen = map_viewport(mapWidget);
    if (!screen || !window || !game_has_focus() || !GetCursorPos(&mouse) || !ScreenToClient(window, &mouse) ||
        !GetClientRect(window, &area) || area.right < 1 || area.bottom < 1) return false;
    const double x = screen->right * mouse.x / area.right, y = screen->bottom * mouse.y / area.bottom;
    return x >= screen->right - kCornerEdge - kSliderPanelWidth - kAround && x <= screen->right && y >= 0.0 &&
           y <= kCornerEdge + slider_panel_height() + kAround;
}

// The legend's line with the side the resort is seen from. The keys are beside it.
RC::Unreal::UObject* find_face_text(RC::Unreal::UObject* keyHint, std::wstring& line) {
    auto* widget = keyHint;
    for (int i = 0; widget && i < 3; ++i) {
        RC::Unreal::UObject* parent = nullptr;
        widget->ProcessEvent(g_getParentFn, &parent);
        widget = parent;
        auto* text = find_text(widget, false);
        if (!text) continue;
        line = shown_text(text);
        if (text != find_text(keyHint, false)) return text;
    }
    return nullptr;
}

// Every frame while the map is open. True if there is more or less room for names.
bool update_clean_view(std::uintptr_t mapWidget) {
    static auto* isChecked = find_function(L"/Script/UMG.CheckBox:IsChecked", 1);
    auto& view = g_cleanView;
    const bool opened = g_slider.idleTicks >= 11;
    if (mapWidget != view.map) view = {mapWidget};
    auto* corner = distance_slider_panel(mapWidget);
    const bool down = (GetAsyncKeyState('H') & 0x8000) && game_has_focus();
    bool pressed = down && !view.keyDown;
    view.keyDown = down;
    if (corner && g_slider.hide && isChecked) {
        bool clicked = g_slider.hideClicked;
        g_slider.hide->ProcessEvent(isChecked, &clicked);
        pressed = pressed || clicked != g_slider.hideClicked;
        g_slider.hideClicked = clicked;
    }
    const int before = view.stage;
    if (opened || map_left_alone()) view.stage = 0; // everything is there when the map opens
    else if (pressed) view.stage = (view.stage + 1) % 4;

    const auto part = [&](const wchar_t* name) { return map_part(mapWidget, name); };
    // The game may show a panel again at any time, for example in another view.
    const auto hide = [&](RC::Unreal::UObject* panel, bool away, std::uint8_t how) {
        std::uint8_t visibility = kCollapsed;
        if (!panel || !read_at(reinterpret_cast<std::uintptr_t>(panel) + g_along.visibilityOffset, visibility)) return;
        const auto own = view.hidden.find(panel);
        if (away && visibility != kCollapsed && visibility != kHidden) {
            view.hidden[panel] = visibility;
            set_widget_visibility(panel, how);
        } else if (!away && own != view.hidden.end()) {
            if (visibility == how) set_widget_visibility(panel, own->second);
            view.hidden.erase(own);
        }
    };
    // The game's button for hiding the names: its key, X, still does that.
    hide(part(STR("LabelsToggle")), !map_left_alone() && g_slider.hide && corner, kCollapsed);
    if (!view.stage && !before) return false;

    // The slider and buttons come back while the mouse is there, also during a drag.
    view.atCorner = view.stage && (mouse_at_corner(mapWidget) ||
        (view.atCorner && (GetAsyncKeyState(VK_LBUTTON) & 0x8000)));
    hide(corner, view.stage >= 1 && !view.atCorner, kCollapsed);
    hide(part(STR("CardPanel")), view.stage >= 2, kCollapsed);
    hide(part(STR("LegendPanel")), view.stage >= 2, kCollapsed);
    if (g_resolveWeakObject) {
        constexpr std::uint64_t kNothing = 0x00000000FFFFFFFFull; // index -1, serial 0
        const ArrayHeader rows = legend_rows(mapWidget);
        for (std::int32_t i = 0; i < rows.num; ++i) {
            const auto record = rows.data + static_cast<std::size_t>(i) * kLegendRowBytes;
            std::uint8_t kind = 0xFF;
            std::uint64_t pointer = kNothing;
            if (!read_at(record + 8, kind) || !read_at(record, pointer)) break;
            const bool busy = kind == kBusyRow || kind == kVeryBusyRow;
            const bool away = view.stage >= 2 || (view.stage == 1 && busy);
            const auto known = g_hiddenRows.find(i);
            if (away && known == g_hiddenRows.end()) {
                auto* row = reinterpret_cast<RC::Unreal::UObject*>(g_resolveWeakObject(record));
                if (!row) continue;
                g_hiddenRows[i] = {pointer, row};
                if (busy) hide(row, true, kCollapsed);
                safe_copy(reinterpret_cast<void*>(record), &kNothing, sizeof(kNothing));
            } else if (!away && known != g_hiddenRows.end()) {
                safe_copy(reinterpret_cast<void*>(record), &known->second.pointer, sizeof(pointer));
                if (busy) hide(known->second.widget, false, kCollapsed);
                g_hiddenRows.erase(known);
            }
        }
    }
    auto *keys = part(STR("KbmFaceHint")), *pad = part(STR("PadFaceHint"));
    hide(keys, view.stage >= 1, kCollapsed);
    hide(pad, view.stage >= 1, kCollapsed);
    std::wstring line;
    if (auto* text = find_face_text(keys, line)) {
        const auto bracket = line.find_last_of(L"(\uFF08");
        if (view.stage && line != view.shortFace && bracket != std::wstring::npos && bracket > 0) {
            view.face = line;
            view.shortFace = line.substr(0, bracket);
            while (!view.shortFace.empty() && view.shortFace.back() == L' ') view.shortFace.pop_back();
            set_text(text, view.shortFace);
        } else if (!view.stage && !view.face.empty() && line == view.shortFace) {
            set_text(text, view.face);
        }
    }
    if (!view.stage) view.face = view.shortFace = {};
    // The game's own way to hide the names uses the canvas's visibility, so leave that to it.
    const bool fade = view.stage == 3;
    if (auto* names = part(STR("LabelCanvas")); names && g_info.setOpacity && fade != view.namesFaded) {
        float opacity = fade ? 0.f : 1.f;
        names->ProcessEvent(g_info.setOpacity, &opacity);
        view.namesFaded = fade;
    }
    if (view.stage == before) return false;
    if (corner && g_slider.hideText) set_text(g_slider.hideText, hide_caption(view.stage));
    write_status("CLEAN VIEW: " + std::to_string(view.stage));
    return true;
}

// While an easiest way down is lit, a panel below the slider says where it goes, how long it
// is and what its hardest trail is.
struct WayPanel {
    std::uintptr_t map = 0;
    GroundObject panel;
    std::array<RC::Unreal::UObject*, 3> texts{}; // inside the panel
    std::int32_t start = -1, goal = -1;          // the way it tells of, if it shows
    int tries = 0;
} g_wayPanel;

// As wide as the slider's panel, or wider for a long name.
constexpr float kWayPanelText = static_cast<float>(kSliderPanelWidth) - 20.f;

bool create_way_panel(std::uintptr_t mapWidget) {
    auto* leastWidth = find_function(L"/Script/UMG.TextBlock:SetMinDesiredWidth", 4);
    auto* justify = find_function(L"/Script/UMG.TextLayoutWidget:SetJustification", 1);
    CornerPanel corner;
    if (!make_corner_panel(mapWidget, corner)) return false;
    std::array<RC::Unreal::UObject*, 3> texts{};
    for (std::size_t i = 0; i < texts.size(); ++i) {
        const bool title = i == 0;
        if (!add_text(corner.column, corner.like, corner.font, font_height(corner.font), title ? 0.75f : 1.f,
                      title ? L"Easiest way down" : L"")) return false;
        texts[i] = child_at(corner.column, static_cast<std::int32_t>(i));
        if (!texts[i]) return false;
        // The panel grows to the left: on the right the texts stay where they are.
        std::uint8_t right = 2; // ETextJustify
        if (justify) texts[i]->ProcessEvent(justify, &right);
    }
    float width = kWayPanelText;
    if (leastWidth) texts[0]->ProcessEvent(leastWidth, &width);
    set_widget_visibility(corner.panel, kCollapsed);
    auto* slot = add_corner_panel(corner);
    if (!slot) return false;
    std::uint8_t fits = 1; // as large as its texts need
    slot->ProcessEvent(g_canvasSlotSetAutoSizeFn, &fits);
    g_wayPanel = {mapWidget, ground_object(corner.panel), texts};
    write_status("WAY DOWN panel: added to the map");
    return true;
}

// A difficulty by the game's own name for it, which its legend has.
std::wstring difficulty_name(std::uintptr_t mapWidget, int level) {
    const ArrayHeader rows = legend_rows(mapWidget);
    auto* list = legend_row_list(mapWidget, rows);
    for (std::int32_t i = 0; list && i < rows.num; ++i) {
        const auto record = rows.data + static_cast<std::size_t>(i) * kLegendRowBytes;
        std::uint8_t kind = 0xFF, difficulty = 0xFF;
        if (!read_at(record + 8, kind) || !read_at(record + 9, difficulty) || kind != kDifficultyRow ||
            difficulty != level) continue;
        if (auto name = shown_text(find_text(child_at(child_at(list, i), 1), false)); !name.empty()) return name;
    }
    constexpr const wchar_t* kNames[] = {L"Green", L"Blue", L"Red", L"Black"};
    return kNames[std::clamp(level, 0, 3)];
}

// Every frame while the map is open.
void update_way_panel(std::uintptr_t mapWidget) {
    constexpr auto kTurn = std::chrono::seconds(4); // to read the panel and follow the line
    if (g_wayDown.active && g_wayDown.mapWidget == mapWidget && g_wayDown.ends.size() > 1 &&
        g_wayTurn.start == g_wayDown.start && std::chrono::steady_clock::now() - g_wayTurn.since >= kTurn) {
        g_wayTurn.choice = (g_wayDown.choice + 1) % g_wayDown.ends.size();
        g_wayTurn.since = std::chrono::steady_clock::now();
        hooked_highlight_legend(mapWidget); // as if the mouse had just come to the hub
    }
    const bool exists = mapWidget == g_wayPanel.map && ground_object_alive(g_wayPanel.panel);
    if (g_cleanView.stage || !g_wayDown.active || g_wayDown.mapWidget != mapWidget ||
        g_wayDown.choice >= g_wayDown.ends.size() || g_wayDown.ends[g_wayDown.choice].name.empty() ||
        !g_distanceText || map_left_alone()) {
        if (exists && g_wayPanel.start >= 0) set_widget_visibility(g_wayPanel.panel.object, kCollapsed);
        g_wayPanel.start = g_wayPanel.goal = -1;
        return;
    }
    if (!exists) {
        if (mapWidget != g_wayPanel.map) g_wayPanel = {mapWidget};
        if (g_wayPanel.tries >= 20) return;
        const int tries = g_wayPanel.tries + 1;
        if (!create_way_panel(mapWidget)) {
            g_wayPanel = {mapWidget};
            g_wayPanel.tries = tries;
            if (tries == 20) write_status("WARNING: The panel for the easiest way down could not be added to the map.");
            return;
        }
    }
    if (g_wayPanel.start == g_wayDown.start && g_wayPanel.goal == g_wayDown.goal) return;
    const auto write = [&](std::size_t choice) {
        const auto& end = g_wayDown.ends[choice];
        const auto ways = g_wayDown.ends.size();
        RC::Unreal::FText distance;
        g_distanceText(&distance, end.length);
        set_text(g_wayPanel.texts[0], ways < 2 ? std::wstring(L"Easiest way down")
            : L"Easiest way down \u00B7 " + std::to_wstring(choice + 1) + L" of " + std::to_wstring(ways));
        set_text(g_wayPanel.texts[1], L"To " + end.name);
        set_text(g_wayPanel.texts[2], distance.ToString() + L" \u00B7 Hardest: " +
                                      difficulty_name(mapWidget, end.hardest) +
                                      (end.closed ? L" \u00B7 Part closed" : L""));
    };
    // As wide as the widest of the ways from this hub, so that it keeps still while they
    // take turns.
    static auto* leastWidth = find_function(L"/Script/UMG.TextBlock:SetMinDesiredWidth", 4);
    if (leastWidth) {
        float width = kWayPanelText;
        g_wayPanel.texts[0]->ProcessEvent(leastWidth, &width);
        for (std::size_t i = 0; i < g_wayDown.ends.size(); ++i) {
            write(i);
            for (auto* text : g_wayPanel.texts) {
                text->ProcessEvent(g_along.prepass, nullptr);
                const Vector2D size = desired_size(text);
                if (size.x < 1000.0) width = std::max(width, static_cast<float>(std::ceil(size.x)));
            }
        }
        g_wayPanel.texts[0]->ProcessEvent(leastWidth, &width);
    }
    write(g_wayDown.choice);
    if (auto* slot = canvas_slot_of(g_wayPanel.panel.object)) {
        const bool slider = distance_slider_panel(mapWidget) && !g_slider.collapsed;
        Vector2D position{-kCornerEdge, kCornerEdge + (slider ? slider_panel_height() + 8.0 : 0.0)};
        slot->ProcessEvent(g_along.setPosition, &position);
    }
    set_widget_visibility(g_wayPanel.panel.object, kHitTestInvisible);
    g_wayPanel.start = g_wayDown.start;
    g_wayPanel.goal = g_wayDown.goal;
}

// Works the limit out for the slider and the side the resort is seen from.
void update_far_limit(const MapCamera& camera) {
    constexpr double kFade = 0.06; // of the resort's depth
    FarLimit limit;
    limit.version = g_farLimit.version;
    const double length = std::hypot(camera.forward.x, camera.forward.y);
    if (g_slider.value < 1.f && !g_resortPoints.empty() && length > 1e-6) {
        limit.dx = camera.forward.x / length;
        limit.dy = camera.forward.y / length;
        double nearest = std::numeric_limits<double>::infinity(), furthest = -nearest;
        for (const auto& p : g_resortPoints) {
            const double at = p.x * limit.dx + p.y * limit.dy;
            nearest = std::min(nearest, at);
            furthest = std::max(furthest, at);
        }
        const double depth = furthest - nearest;
        if (depth > 1.0) {
            limit.on = true;
            limit.width = depth * kFade;
            limit.start = nearest + depth * (1.0 + kFade) * g_slider.value - limit.width;
        }
    }
    if (limit.on != g_farLimit.on ||
        (limit.on && (std::abs(limit.start - g_farLimit.start) > 100.0 ||
                      std::abs(limit.width - g_farLimit.width) > 100.0 ||
                      std::abs(limit.dx - g_farLimit.dx) + std::abs(limit.dy - g_farLimit.dy) > 1e-4))) {
        ++limit.version;
        g_farLimit = limit;
    }
}

// The points of a line on the map, to find the nearest one to a place. They are kept in
// blocks of neighbours, so that most of them need not be looked at.
class PointChain {
public:
    void add(const Vector2D& p) {
        if (m_points.size() % kBlock == 0) m_boxes.push_back(kNoBox);
        m_boxes.back() = joined(m_boxes.back(), {p.x, p.y, p.x, p.y});
        m_points.push_back(p);
    }
    bool empty() const { return m_points.empty(); }
    // The first of the nearest points. `guess` is one that is likely to be near.
    std::size_t nearest(const Vector2D& p, std::size_t guess) const {
        const auto square = [&](std::size_t i) {
            const double x = m_points[i].x - p.x, y = m_points[i].y - p.y;
            return x * x + y * y;
        };
        std::size_t found = guess;
        double best = square(guess);
        for (std::size_t block = 0; block < m_boxes.size(); ++block) {
            const auto& box = m_boxes[block];
            const double x = std::max(std::max(box.left - p.x, p.x - box.right), 0.0);
            const double y = std::max(std::max(box.top - p.y, p.y - box.bottom), 0.0);
            if (x * x + y * y > best) continue;
            const std::size_t end = std::min((block + 1) * kBlock, m_points.size());
            for (std::size_t i = block * kBlock; i < end; ++i) {
                const double d = square(i);
                if (d < best || (d == best && i < found)) { best = d; found = i; }
            }
        }
        return found;
    }

private:
    static constexpr std::size_t kBlock = 8;
    std::vector<Vector2D> m_points;
    std::vector<LabelBox> m_boxes; // around each block
};

// Finds where lines on the map are in the resort, and so how much of them to show.
class LimitedLines {
public:
    explicit LimitedLines(const MapCamera& camera) : m_camera(camera) {}

    // For each point of a line: 0 = shown, up to kLimitSteps = past the limit.
    std::vector<std::uint8_t> steps(std::int32_t index, const std::vector<Vector2D>& points) {
        const auto& line = known(index);
        std::vector<std::uint8_t> result(points.size(), line.all);
        if (!line.crosses) return result;
        std::size_t at = 0;
        for (std::size_t p = 0; p < points.size(); ++p) {
            at = line.places.nearest(points[p], at);
            result[p] = line.steps[at];
        }
        return result;
    }

    void apply(LineFacing& line) {
        // A line's own points can be far apart, those of a lift most of all.
        constexpr double kLongest = 12.0;
        if (known(line.index).crosses) {
            LineFacing fine;
            fine.index = line.index;
            for (std::size_t i = 0; i < line.points.size(); ++i) {
                const auto add = [&](const Vector2D& p, std::uint8_t visible, std::uint8_t inserted) {
                    fine.points.push_back(p);
                    fine.visible.push_back(visible);
                    fine.inserted.push_back(inserted);
                    fine.steps.push_back(line.steps[i]);
                };
                add(line.points[i], line.visible[i], 0);
                if (i + 1 == line.points.size()) break;
                const auto &a = line.points[i], &b = line.points[i + 1];
                const int parts = std::clamp(static_cast<int>(distance(a, b) / kLongest) + 1, 1, 300);
                for (int n = 1; n < parts; ++n) {
                    const double t = static_cast<double>(n) / parts;
                    add({a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t}, line.visible[i] && line.visible[i + 1], 1);
                }
            }
            line = std::move(fine);
        }
        const auto limits = steps(line.index, line.points);
        for (std::size_t i = 0; i < limits.size(); ++i)
            line.steps[i] = static_cast<std::uint8_t>(line.steps[i] + kFacingCodes * limits[i]);
    }

private:
    struct Line {
        bool crosses = false;
        std::uint8_t all = 0;            // if it does not cross the limit
        PointChain places;               // otherwise: on the map, with the step of each
        std::vector<std::uint8_t> steps;
    };
    const Line& known(std::int32_t index) {
        const auto [entry, added] = m_lines.try_emplace(index);
        auto& line = entry->second;
        const auto item = g_itemLines.find(index);
        if (!added || item == g_itemLines.end()) return line;
        std::uint8_t least = kLimitSteps, most = 0;
        for (const auto& p : item->second) {
            const auto step = static_cast<std::uint8_t>(std::lround((1.0 - g_farLimit.shown(p.x, p.y)) * kLimitSteps));
            least = std::min(least, step);
            most = std::max(most, step);
            if (!(m_camera.depth(p) > 1.0)) continue;
            line.places.add(m_camera.project(p));
            line.steps.push_back(step);
        }
        line.crosses = least != most && !line.places.empty();
        line.all = least;
        return line;
    }
    const MapCamera& m_camera;
    std::unordered_map<std::int32_t, Line> m_lines;
};

// Peaks only come as places on the screen: each goes with the trail or lift next to it.
void limit_peaks(std::uintptr_t layer, const MapCamera& camera) {
    ArrayHeader peaks{};
    if (!read_at(layer + kLayerPeaksOffset, peaks) || !peaks.data || peaks.num < 1 || peaks.num > 1024 ||
        peaks.max < peaks.num) return;
    std::vector<std::pair<Vector2D, bool>> places;
    for (const auto& p : g_resortPoints)
        if (camera.depth(p) > 1.0) places.emplace_back(camera.project(p), g_farLimit.shown(p.x, p.y) >= 0.5);
    for (std::int32_t i = 0; i < peaks.num; ++i) {
        Vector2D peak{};
        if (!read_at(peaks.data + static_cast<std::uintptr_t>(i) * sizeof(Vector2D), peak)) return;
        double best = std::numeric_limits<double>::infinity();
        bool shown = true;
        for (const auto& [at, inReach] : places) {
            const double x = at.x - peak.x, y = at.y - peak.y, d = x * x + y * y;
            if (d < best) { best = d; shown = inReach; }
        }
        if (shown) g_shownPeaks.push_back(peak);
    }
    g_peaksInstalled = peaks.num;
}

// Puts the labels back where the game had them, as it does itself when the camera moves,
// before working out again which ones to hide or to move.
void put_back_labels(std::uintptr_t mapWidget) {
    std::vector<PlacedLabel> placed;
    if (mapWidget != g_checkedMapWidget || !read_placed_labels(mapWidget, placed)) return;
    std::unordered_map<std::uint64_t, RC::Unreal::UObject*> known;
    for (const auto& label : g_checkedLabels) known[label.handle] = label.widget;
    for (const auto& item : placed) {
        const auto found = known.find(item.handle);
        std::uint8_t inView = 0;
        if (found == known.end() || !read_at(item.record + kPlacedLabelInViewOffset, inView)) continue;
        set_widget_visibility(found->second, inView ? kHitTestInvisible : kHidden);
        auto* slot = inView ? canvas_slot_of(found->second) : nullptr;
        Vector2D corner{item.box.left, item.box.top};
        if (slot) slot->ProcessEvent(g_along.setPosition, &corner);
    }
}

// Works out g_mapLines.linesInReach and bowlsInReach.
void apply_limit_to_lines(LimitedLines& limited) {
    auto& map = g_mapLines;
    map.linesInReach = map.lines;
    map.bowlsInReach = map.bowls;
    if (!hides_covered())
        for (auto* lines : {&map.linesInReach, &map.bowlsInReach})
            for (auto& path : *lines) path.visible.assign(path.points.size(), 1);
    for (std::size_t i = 0; i < map.linesInReach.size() && i < g_lineFacing.size(); ++i) {
        auto& path = map.linesInReach[i];
        const auto& line = g_lineFacing[i];
        if (line.index != path.index || line.points.empty()) continue;
        path.points = line.points;
        path.visible.resize(line.points.size());
        for (std::size_t k = 0; k < line.points.size(); ++k)
            path.visible[k] = (!hides_covered() || line.visible[k]) &&
                              line.steps[k] / kFacingCodes * 2 < kLimitSteps;
    }
    for (auto& path : map.bowlsInReach) {
        const auto limits = limited.steps(path.index, path.points);
        for (std::size_t k = 0; k < limits.size(); ++k)
            if (limits[k] * 2 >= kLimitSteps) path.visible[k] = 0;
    }
}

// Works out for each point of a trail how much of its slope faces away from the camera,
// as a step from 0 to kFacingSteps.
void face_steps(const StrokePath& path, const std::vector<GroundPoint>& line, const MapCamera& camera,
                std::vector<std::uint8_t>& steps) {
    constexpr double kShortest = 60.0; // on screen: a shorter stretch joins the one beside it
    std::vector<double> away;
    away.reserve(line.size());
    for (const auto& point : line) away.push_back(turned_away(point, camera.origin));
    PointChain places;         // of the ground on the map
    std::vector<double> known; // how much each faces away
    for (std::size_t k = 0; k < line.size(); ++k) {
        if (!(camera.depth(line[k].place) > 1.0)) continue;
        // The average of about 150 m, so that small bumps do not matter.
        const std::size_t from = k >= 3 ? k - 3 : 0, to = std::min(k + 3, line.size() - 1);
        double sum = 0.0;
        for (std::size_t n = from; n <= to; ++n) sum += away[n];
        places.add(camera.project(line[k].place));
        known.push_back(sum / static_cast<double>(to - from + 1));
    }
    if (places.empty()) return;
    const std::size_t count = path.points.size();
    for (std::size_t p = 0, at = 0; p < count; ++p) {
        at = places.nearest(path.points[p], at);
        steps[p] = static_cast<std::uint8_t>(std::lround(known[at] * kFacingSteps));
    }
    // Stretch by stretch: one that is too short takes the step before it.
    for (std::size_t from = 0, to = 1; from + 1 < count; from = to, to = from + 1) {
        double length = 0.0;
        for (;; ++to) {
            length += distance(path.points[to - 1], path.points[to]);
            if (to + 1 >= count || steps[to] != steps[from]) break;
        }
        if (length < kShortest)
            std::fill(steps.begin() + static_cast<std::ptrdiff_t>(from), steps.begin() + static_cast<std::ptrdiff_t>(to),
                      from > 0 ? steps[from - 1] : steps[to]);
    }
    if (count > 1) steps[count - 1] = steps[count - 2];
}

// Runs whenever the game has projected its lines, so also while the camera moves.
void update_line_facing(std::uintptr_t mapWidget) {
    g_lineFacing.clear();
    g_mapLines.linesInReach.clear();
    g_mapLines.bowlsInReach.clear();
    ++g_mapLines.version;
    g_shownPeaks.clear();
    g_peaksInstalled = -1;
    const auto camera = map_camera(mapWidget);
    if (camera) update_far_limit(*camera);
    if (!camera || (!hides_covered() && !g_farLimit.on) || g_trailGround.empty() ||
        !have_map_lines(mapWidget) || g_mapLines.lines.empty()) {
        g_farLimit.on = false;
        return;
    }
    LimitedLines limited(*camera);
    g_lineFacing.resize(g_mapLines.lines.size());
    std::vector<std::uint8_t> steps;
    const auto is_zero = [](std::uint8_t v) { return v == 0; };
    int faded = 0;
    for (std::size_t i = 0; i < g_mapLines.lines.size(); ++i) {
        const auto& path = g_mapLines.lines[i];
        if (path.points.empty()) continue;
        steps.assign(path.points.size(), 0);
        if (hides_covered())
            if (const auto ground = g_trailGround.find(path.index); ground != g_trailGround.end())
                face_steps(path, ground->second.line, *camera, steps);
        if (!g_farLimit.on && std::all_of(steps.begin(), steps.end(), is_zero)) continue;
        LineFacing line{path.index, path.points, path.visible,
                        std::vector<std::uint8_t>(path.points.size(), 0), steps};
        if (g_farLimit.on) {
            limited.apply(line);
            if (std::all_of(line.steps.begin(), line.steps.end(), is_zero)) continue;
        }
        ++faded;
        g_lineFacing[i] = std::move(line);
    }
    if (g_farLimit.on) {
        apply_limit_to_lines(limited);
        limit_peaks(g_mapLines.layer, *camera);
    }
    static unsigned int logs = 0;
    if (logs++ % 200 == 0 && logs < 4000)
        write_status("FACING: lines=" + std::to_string(g_mapLines.lines.size()) +
                     " faded=" + std::to_string(faded));
}

// The furthest trail or lift in front of the camera.
double furthest_resort_point(const MapCamera& camera) {
    if (camera == g_furthestPoint.camera) return g_furthestPoint.distance;
    double furthest = 0.0; // squared
    for (const auto& p : g_resortPoints) {
        const Vector3D d{p.x - camera.origin.x, p.y - camera.origin.y, p.z - camera.origin.z};
        if (MapCamera::dot(d, camera.forward) > 1.0) furthest = std::max(furthest, MapCamera::dot(d, d));
    }
    g_furthestPoint = {camera, std::sqrt(furthest)};
    return g_furthestPoint.distance;
}

// --- Hubs on summits ------------------------------------------------------------
// The game centres a hub's label on the hub. On a summit or a ridge every line runs down
// from there, so a label without a sign is clearer just above it. On a slope, or where only
// trails pass, lines come from above as well: the label stays.
struct HubGround { Vector3D centre{}; bool summit = false; };
std::map<Guid, HubGround> g_hubGrounds; // by the hub's ID

// On a summit or ridge the ground around is lower in most directions; on a slope it is lower
// in about half of them.
bool stands_on_summit(RC::Unreal::UObject* context, const Vector3D& centre, const std::string& name) {
    constexpr int kDirections = 16;
    constexpr double kDistances[] = {10000.0, 15000.0, 20000.0, 30000.0, 40000.0};
    constexpr double kLevel = 0.03;       // a gentler slope than this counts as level
    constexpr double kMostlyLower = 0.66; // share of the ground around that has to be lower
    const double here = ground_height(context, centre.x, centre.y);
    if (here == 0.0) return false;
    double lower = 0.0, known = 0.0;
    for (const double away : kDistances)
        for (int i = 0; i < kDirections; ++i) {
            const double angle = i * 2.0 * std::numbers::pi / kDirections;
            const double height = ground_height(context, centre.x + away * std::cos(angle),
                                                centre.y + away * std::sin(angle));
            if (height == 0.0) continue; // no terrain there
            const double rise = height - here;
            known += 1.0;
            lower += rise < -kLevel * away ? 1.0 : rise <= kLevel * away ? 0.5 : 0.0;
        }
    const double share = known > 0.0 ? lower / known : 0.0;
    const bool summit = share >= kMostlyLower;
    write_status("SUMMIT " + std::string(summit ? "yes " : "no  ") + name + " lower=" +
                 std::to_string(static_cast<int>(std::lround(share * 100.0))) + "%");
    return summit;
}

// Runs right after the game has placed the labels. The game keeps each label's box and its
// distance from the hub, and uses those when the camera moves and to find the name under the
// mouse, so they change along with the widget.
void raise_summit_labels(std::uintptr_t mapWidget, std::uintptr_t sourceContext) {
    constexpr double kClearance = 5.0; // above the hub: room for the station's symbol
    g_raisedSummits.clear();
    g_yieldingHubs.clear();
    std::vector<PlacedLabel> placed;
    auto* canvas = label_canvas(mapWidget);
    const ArrayHeader items = source_records(sourceContext), hubs = hub_records(sourceContext);
    if (map_left_alone() || !g_facilitiesKnown || !g_along.ready || !g_ground.terrain || !g_ground.height ||
        !canvas || !items.num || !hubs.num || !read_placed_labels(mapWidget, placed)) return;
    auto* context = reinterpret_cast<RC::Unreal::UObject*>(mapWidget);
    const auto children = canvas_children(canvas);
    const auto viewport = map_viewport(mapWidget);
    std::vector<Vector3D> stations; // both ends of every lift
    for (std::int32_t i = 0; i < items.num; ++i) {
        std::uint8_t shape = 0xFF;
        if (!read_at(source_record(items, i), shape) || shape != 1) continue;
        const auto line = record_points(source_record(items, i));
        if (line.size() < 2) continue;
        stations.push_back(line.front());
        stations.push_back(line.back());
    }
    const auto has_station = [&](std::uintptr_t hub) {
        constexpr double kMargin = 2000.0; // 20 m around the hub's box
        Vector3D low{}, high{};
        return read_at(hub + kHubBoxOffset, low) && read_at(hub + kHubBoxOffset + sizeof(Vector3D), high) &&
               std::any_of(stations.begin(), stations.end(), [&](const Vector3D& p) {
                   return p.x >= low.x - kMargin && p.x <= high.x + kMargin &&
                          p.y >= low.y - kMargin && p.y <= high.y + kMargin; });
    };
    // Moves a label and what the game keeps about its place.
    const auto shift = [&](PlacedLabel& item, double x, double y) {
        Vector2D distance{};
        const auto child = children.find(static_cast<std::uint32_t>(item.handle));
        auto* slot = child == children.end() ? nullptr : canvas_slot_of(child->second);
        if (!slot || !read_at(item.record + kPlacedLabelDistanceOffset, distance)) return false;
        item.box = {item.box.left + x, item.box.top + y, item.box.right + x, item.box.bottom + y};
        distance = {distance.x + x, distance.y + y};
        safe_copy(reinterpret_cast<void*>(item.record + kPlacedLabelBoxOffset), &item.box, sizeof(item.box));
        safe_copy(reinterpret_cast<void*>(item.record + kPlacedLabelDistanceOffset), &distance, sizeof(distance));
        Vector2D corner{item.box.left, item.box.top};
        slot->ProcessEvent(g_along.setPosition, &corner);
        return true;
    };
    const auto covers = [](const LabelBox& a, const LabelBox& b) {
        const bool empty = b.right - b.left < 1.0 || b.bottom - b.top < 1.0; // a hidden altitude
        return !empty && overlap(a, b);
    };
    std::string raised, kept;
    struct Summit { std::size_t label; std::string name; };
    std::vector<Summit> summits;
    for (std::size_t i = 0; i < placed.size(); ++i) {
        auto& item = placed[i];
        if (item.category != kHubLabel || item.index < 0 || item.index >= hubs.num) continue;
        const auto hub = hub_record(hubs, item.index);
        Guid id{};
        if (!read_at(hub, id)) continue;
        const auto name = ascii(text_at(hub + kHubNameOffset));
        auto& ground = g_hubGrounds[id];
        if (ground.centre.x != item.anchor.x || ground.centre.y != item.anchor.y)
            ground = {item.anchor, stands_on_summit(context, item.anchor, name)};
        if (has_ticket_office(id)) continue;
        if (ground.summit && has_station(hub)) {
            summits.push_back({i, name});
        } else {
            g_yieldingHubs.insert(item.handle);
            if (ground.summit) kept += " [" + name + ": no lift]";
        }
    }
    // Wherever the game put the label, also beside or below the hub. A second round,
    // as a summit without room may get it when the one beside it has moved.
    for (std::size_t turn = 0; turn < summits.size() * 2; ++turn) {
        const auto& [i, name] = summits[turn % summits.size()];
        const bool last = turn >= summits.size();
        auto& item = placed[i];
        if (g_raisedSummits.count(item.handle)) continue;
        Vector2D distance{}; // from the hub to the label's top left corner
        const double width = item.box.right - item.box.left, height = item.box.bottom - item.box.top;
        if (!read_at(item.record + kPlacedLabelDistanceOffset, distance) || !(width > 1.0) || !(height > 1.0) ||
            !(std::abs(distance.x) < 3000.0) || !(std::abs(distance.y) < 3000.0)) continue;
        const Vector2D hub{item.box.left - distance.x, item.box.top - distance.y};
        LabelBox box{hub.x - width / 2, hub.y - kClearance - height, hub.x + width / 2, hub.y - kClearance};
        // Stay on the screen if the hub is on it.
        if (viewport && hub.y > viewport->top && box.top < viewport->top + 2.0) {
            box.bottom += viewport->top + 2.0 - box.top;
            box.top = viewport->top + 2.0;
        }
        // Only the sign of a hub with a ticket office and other raised summits keep their
        // place. Beside those is fine too, as long as the label is still above its hub.
        const auto blocker = [&](const LabelBox& at) -> const LabelBox* {
            for (std::size_t n = 0; n < placed.size(); ++n) {
                const auto& other = placed[n];
                if (n == i || other.category != kHubLabel || !covers(at, other.box) ||
                    g_yieldingHubs.count(other.handle)) continue;
                if (!g_raisedSummits.count(other.handle) &&
                    std::any_of(summits.begin(), summits.end(), [&](const Summit& s) { return s.label == n; }))
                    continue; // not at its own place yet
                return &other.box;
            }
            return nullptr;
        };
        if (const auto* sign = blocker(box)) {
            const double right = sign->right + 2.0 - box.left, left = sign->left - 2.0 - box.right;
            bool room = false;
            for (const double aside : {right < -left ? right : left, right < -left ? left : right}) {
                const LabelBox there{box.left + aside, box.top, box.right + aside, box.bottom};
                if (std::abs(aside) > width / 2 + 10.0 || blocker(there)) continue;
                box = there;
                room = true;
                break;
            }
            if (!room) {
                if (!last) continue;
                kept += " [" + name + ": no room]";
                g_yieldingHubs.insert(item.handle); // left where it is, unless a raised one covers it
                continue;
            }
        }
        // Names of trails and lifts in the way make room if they can. Most of them go
        // along their line later; hide_covered_places hides one that is still here then.
        struct Move { std::size_t label; double x, y; };
        std::vector<Move> moves;
        for (std::size_t n = 0; n < placed.size(); ++n) {
            const auto& other = placed[n].box;
            if (placed[n].category != kLineLabel || !covers(box, other)) continue;
            constexpr double kGap = 2.0, kFurthest = 160.0;
            const std::array<Vector2D, 4> ways{{{box.right + kGap - other.left, 0.0},
                                                {box.left - kGap - other.right, 0.0},
                                                {0.0, box.bottom + kGap - other.top},
                                                {0.0, box.top - kGap - other.bottom}}};
            double best = kFurthest;
            Move move{n, 0.0, 0.0};
            for (const auto& way : ways) {
                const double length = std::abs(way.x) + std::abs(way.y);
                const LabelBox there{other.left + way.x, other.top + way.y, other.right + way.x, other.bottom + way.y};
                if (length >= best || covers(there, box)) continue;
                bool free = true;
                for (std::size_t k = 0; k < placed.size() && free; ++k)
                    free = k == n || k == i || !covers(there, placed[k].box);
                for (const auto& earlier : moves) {
                    const auto& from = placed[earlier.label].box;
                    free = free && !covers(there, {from.left + earlier.x, from.top + earlier.y,
                                                   from.right + earlier.x, from.bottom + earlier.y});
                }
                if (free) { best = length; move = {n, way.x, way.y}; }
            }
            if (best < kFurthest) moves.push_back(move);
        }
        const double across = box.left - item.box.left, down = box.top - item.box.top;
        if (!shift(item, across, down)) continue;
        g_raisedSummits.insert(item.handle);
        for (const auto& move : moves) shift(placed[move.label], move.x, move.y);
        raised += " [" + name + " " + std::to_string(static_cast<int>(across)) + "," +
                  std::to_string(static_cast<int>(down)) + "]";
    }
    static int reports = 0;
    if (reports++ < 150) write_status("SUMMIT raised:" + raised + (kept.empty() ? "" : " left:" + kept));
}

// A bowl's area as a sheet of squares that follows the terrain and stays above it. All
// lengths are centimetres.
GroundMesh ground_mesh(const std::vector<Vector3D>& ring,
                       const std::function<double(double, double)>& height) {
    constexpr double kFade = 2000.0, kLift = 400.0, kMostBridge = 500.0;
    GroundMesh mesh;
    const std::size_t count = ring.size();
    double left = std::numeric_limits<double>::max(), right = std::numeric_limits<double>::lowest();
    double low = left, high = right;
    for (const auto& p : ring) {
        left = std::min(left, p.x); right = std::max(right, p.x);
        low = std::min(low, p.y); high = std::max(high, p.y);
    }
    const double cell = std::max(1000.0, std::sqrt((right - left) * (high - low) / 60000.0));
    if (count < 3 || !std::isfinite(cell)) return mesh;
    // The grid starts on a multiple of the cell, so neighbouring bowls line up.
    const double x0 = std::floor(left / cell) * cell, y0 = std::floor(low / cell) * cell;
    const int nx = static_cast<int>(std::ceil((right - x0) / cell)) + 1;
    const int ny = static_cast<int>(std::ceil((high - y0) / cell)) + 1;
    const auto corner = [nx](int i, int j) { return static_cast<std::size_t>(j * nx + i); };

    // Distance to the outline; zero outside it.
    std::vector<double> depths(static_cast<std::size_t>(nx * ny));
    for (int j = 0; j < ny; ++j)
        for (int i = 0; i < nx; ++i) {
            const double x = x0 + i * cell, y = y0 + j * cell;
            double best = std::numeric_limits<double>::max();
            bool inside = false;
            for (std::size_t k = 0; k < count; ++k) {
                const auto &a = ring[k], &b = ring[(k + 1) % count];
                const double dx = b.x - a.x, dy = b.y - a.y, length = dx * dx + dy * dy;
                if ((a.y > y) != (b.y > y) && x < a.x + dx * (y - a.y) / dy) inside = !inside;
                const double t = length > 0.0
                    ? std::clamp(((x - a.x) * dx + (y - a.y) * dy) / length, 0.0, 1.0) : 0.0;
                best = std::min(best, std::hypot(x - a.x - t * dx, y - a.y - t * dy));
            }
            depths[corner(i, j)] = inside ? best : 0.0;
        }
    const auto used = [&](int i, int j) { // a square with at least one visible corner
        return depths[corner(i, j)] > 0.0 || depths[corner(i + 1, j)] > 0.0 ||
               depths[corner(i, j + 1)] > 0.0 || depths[corner(i + 1, j + 1)] > 0.0;
    };

    // Terrain heights at half the cell size, looked up when first needed.
    const int hx = nx * 2 - 1, hy = ny * 2 - 1;
    std::vector<double> heights(static_cast<std::size_t>(hx * hy),
                                std::numeric_limits<double>::quiet_NaN());
    const auto ground = [&](int i, int j) {
        auto& value = heights[static_cast<std::size_t>(j * hx + i)];
        if (std::isnan(value)) value = height(x0 + i * cell / 2, y0 + j * cell / 2);
        return value;
    };

    // Distant terrain is drawn coarsely and bridges hollows: stay above that
    // bridge, in both directions, but do not float high over deep gullies.
    std::vector<double> sheet(depths.size(), 0.0);
    std::vector<std::uint8_t> needed(depths.size(), 0);
    for (int j = 0; j + 1 < ny; ++j)
        for (int i = 0; i + 1 < nx; ++i)
            if (used(i, j))
                for (const auto v : {corner(i, j), corner(i + 1, j), corner(i, j + 1), corner(i + 1, j + 1)})
                    needed[v] = 1;
    for (int j = 0; j < ny; ++j)
        for (int i = 0; i < nx; ++i) {
            if (!needed[corner(i, j)]) continue;
            double z = ground(i * 2, j * 2);
            for (const int reach : {1, 2, 4}) {
                if (i >= reach && i + reach < nx)
                    z = std::max(z, (ground((i - reach) * 2, j * 2) + ground((i + reach) * 2, j * 2)) / 2);
                if (j >= reach && j + reach < ny)
                    z = std::max(z, (ground(i * 2, (j - reach) * 2) + ground(i * 2, (j + reach) * 2)) / 2);
            }
            sheet[corner(i, j)] = std::min(z, ground(i * 2, j * 2) + kMostBridge);
        }
    // A ridge between two corners would poke through the flat square between
    // them: lift the ends of every edge and diagonal until its middle is clear.
    const auto clear = [&](std::size_t a, std::size_t b, double middle) {
        const double missing = middle - (sheet[a] + sheet[b]) / 2;
        if (missing > 0.0) { sheet[a] += missing; sheet[b] += missing; }
    };
    for (int j = 0; j + 1 < ny; ++j)
        for (int i = 0; i + 1 < nx; ++i) {
            if (!used(i, j)) continue;
            const auto a = corner(i, j), b = corner(i, j + 1), d = corner(i + 1, j), e = corner(i + 1, j + 1);
            clear(a, d, ground(i * 2 + 1, j * 2));
            clear(a, b, ground(i * 2, j * 2 + 1));
            clear(b, e, ground(i * 2 + 1, j * 2 + 2));
            clear(d, e, ground(i * 2 + 2, j * 2 + 1));
            clear(b, d, ground(i * 2 + 1, j * 2 + 1)); // the diagonal of the two triangles
        }

    // Fade over 20 m, or less in a bowl too narrow to reach full strength then.
    const double deepest = *std::max_element(depths.begin(), depths.end());
    const double fade = std::max(100.0, std::min(kFade, deepest * 0.7));
    std::vector<std::int32_t> placed(depths.size(), -1);
    const auto place = [&](int i, int j) {
        auto& number = placed[corner(i, j)];
        if (number < 0) {
            number = static_cast<std::int32_t>(mesh.points.size());
            mesh.points.push_back({x0 + i * cell, y0 + j * cell, sheet[corner(i, j)] + kLift});
            const double f = std::clamp(depths[corner(i, j)] / fade, 0.0, 1.0);
            mesh.strength.push_back(static_cast<float>(f * f * (3.0 - 2.0 * f)));
        }
        return number;
    };
    for (int j = 0; j + 1 < ny; ++j)
        for (int i = 0; i + 1 < nx; ++i) {
            if (!used(i, j)) continue;
            const auto a = place(i, j), b = place(i, j + 1), d = place(i + 1, j), e = place(i + 1, j + 1);
            // Unreal's front faces: the reverse of the mathematical order.
            for (const std::int32_t v : {a, b, d, b, e, d}) mesh.triangles.push_back(v);
        }
    return mesh;
}

// Cuts stripes out of a sheet that look straight from the player's camera,
// however the terrain bends: every edge lies in a plane through the camera.
GroundMesh cut_straight_stripes(const GroundMesh& mesh, const GroundView& view) {
    constexpr double kMargin = 150.0, kNear = 500.0; // map units, centimetres
    const auto& camera = view.camera;
    struct Corner { double across, depth, x, y; };
    std::vector<Corner> corners;
    corners.reserve(mesh.points.size());
    for (const auto& p : mesh.points) {
        const Vector3D d{p.x - camera.origin.x, p.y - camera.origin.y, p.z - camera.origin.z};
        // Map position multiplied by depth, which is linear in space.
        const double depth = MapCamera::dot(d, camera.forward);
        const double x = camera.centre.x * depth + camera.scale.x * MapCamera::dot(d, camera.right);
        const double y = camera.centre.y * depth - camera.scale.y * MapCamera::dot(d, camera.up);
        const double divisor = std::max(depth, 1.0);
        corners.push_back({across_stripes({x, y}), depth, x / divisor, y / divisor});
    }
    struct Point { Vector3D at; double strength, across, depth; };
    const auto clip = [](const std::array<Point, 8>& from, int count, std::array<Point, 8>& to,
                         double edge, double sign) {
        int kept = 0;
        for (int i = 0; i < count; ++i) {
            const auto &a = from[static_cast<std::size_t>(i)];
            const auto &b = from[static_cast<std::size_t>((i + 1) % count)];
            const double da = sign * (a.across - edge * a.depth), db = sign * (b.across - edge * b.depth);
            if (da >= 0.0) to[static_cast<std::size_t>(kept++)] = a;
            if ((da >= 0.0) != (db >= 0.0)) {
                const double t = da / (da - db);
                const auto mix = [t](double p, double q) { return p + (q - p) * t; };
                to[static_cast<std::size_t>(kept++)] = {
                    {mix(a.at.x, b.at.x), mix(a.at.y, b.at.y), mix(a.at.z, b.at.z)},
                    mix(a.strength, b.strength), mix(a.across, b.across), mix(a.depth, b.depth)};
            }
        }
        return kept;
    };
    GroundMesh cut;
    cut.points.reserve(mesh.points.size() * 2);
    for (std::size_t i = 0; i + 2 < mesh.triangles.size(); i += 3) {
        std::array<Point, 8> triangle{}, half{}, piece{};
        double low = 1e18, high = -1e18, left = 1e18, right = -1e18, top = 1e18, bottom = -1e18;
        double strength = 0.0, nearest = 1e18;
        for (std::size_t k = 0; k < 3; ++k) {
            const auto v = static_cast<std::size_t>(mesh.triangles[i + k]);
            const auto& c = corners[v];
            triangle[k] = {mesh.points[v], mesh.strength[v], c.across, c.depth};
            nearest = std::min(nearest, c.depth);
            strength = std::max(strength, triangle[k].strength);
            const double s = c.across / std::max(c.depth, 1.0);
            low = std::min(low, s); high = std::max(high, s);
            left = std::min(left, c.x); right = std::max(right, c.x);
            top = std::min(top, c.y); bottom = std::max(bottom, c.y);
        }
        if (strength <= 0.0 || nearest < kNear || right < view.box.left - kMargin ||
            left > view.box.right + kMargin || bottom < view.box.top - kMargin ||
            top > view.box.bottom + kMargin) continue;
        double edge = view.stripes + std::floor((low - view.stripes) / kStripePeriod) * kStripePeriod;
        for (int bands = 0; edge < high && bands < 400; edge += kStripePeriod, ++bands) {
            int count = clip(triangle, 3, half, edge, 1.0);
            if (count < 3) continue;
            count = clip(half, count, piece, edge + kStripeWidth, -1.0);
            if (count < 3) continue;
            const auto first = static_cast<std::int32_t>(cut.points.size());
            for (int k = 0; k < count; ++k) {
                cut.points.push_back(piece[static_cast<std::size_t>(k)].at);
                cut.strength.push_back(static_cast<float>(piece[static_cast<std::size_t>(k)].strength));
            }
            for (std::int32_t k = 1; k + 1 < count; ++k)
                for (const std::int32_t v : {first, first + k, first + k + 1}) cut.triangles.push_back(v);
        }
        if (cut.points.size() > 150000) break;
    }
    return cut;
}

void set_ground_section(RC::Unreal::UObject* surface, int index, const GroundMesh& mesh, float opacity) {
    const std::vector<Vector3D> normals(mesh.points.size(), Vector3D{0.0, 0.0, 1.0});
    const std::vector<Vector2D> uvs(mesh.points.size(), Vector2D{0.5, 0.5});
    std::vector<std::array<float, 4>> colors;
    colors.reserve(mesh.points.size());
    for (const float strength : mesh.strength) colors.push_back({1.f, 1.f, 1.f, strength * opacity});
    MeshSectionParams section; // the engine copies these arrays
    section.section = index;
    section.vertices = array_header(mesh.points);
    section.triangles = array_header(mesh.triangles);
    section.normals = array_header(normals);
    section.uv0 = array_header(uvs);
    section.colors = array_header(colors);
    surface->ProcessEvent(g_ground.section, &section);
}

// The scene mixes linear light, which looks weaker than the interface's mixing.
// These look like kStripeFill and kSoftFill do there.
// Brighter snow shines through more, so the brighter map looks need more by day.
float look_night();

float ground_opacity() {
    constexpr float kOpacity[3][2] = {{0.65f, 0.55f}, {0.74f, 0.72f}, {0.82f, 0.84f}};
    const int style = g_strokeStyle == StrokeStyle::Hatched ? 1 : 0;
    const float day = kOpacity[std::clamp(g_mapLook, 0, 2)][style];
    return day + (kOpacity[0][style] - day) * look_night();
}

static_assert(sizeof(std::array<float, 3>) == 12);
std::array<float, 3> look_ground_tint();
float look_strength();

void tint_ground_bowl(const GroundBowl& bowl) {
    if (!bowl.material) return;
    const auto tint = look_ground_tint();
    // The brighter map looks wash stripes out a little, so make those more vivid.
    const float vivid = g_strokeStyle == StrokeStyle::Hatched ? 1.f + 0.25f * look_strength() : 1.f;
    const float grey = 0.2126f * bowl.color[0] + 0.7152f * bowl.color[1] + 0.0722f * bowl.color[2];
    ColorParams color{RC::Unreal::FName(L"Color"), {0.f, 0.f, 0.f, 1.f}};
    for (std::size_t i = 0; i < 3; ++i)
        color.value[i] = std::max(0.f, grey + (bowl.color[i] - grey) * vivid) * kGroundBrightness * tint[i];
    bowl.material->ProcessEvent(g_ground.color, &color);
}

// Gives the surface its current stripes or sheet. False if nothing is in view.
bool draw_ground_bowl(GroundBowl& bowl, float opacity) {
    const bool hatched = g_strokeStyle == StrokeStyle::Hatched;
    bowl.view = g_groundView.version;
    bowl.opacity = opacity;
    bowl.limit = g_farLimit.version;
    GroundMesh limited; // fading at the limit of the distance slider
    if (g_farLimit.on) {
        limited = bowl.mesh;
        for (std::size_t i = 0; i < limited.points.size(); ++i)
            limited.strength[i] *= static_cast<float>(g_farLimit.shown(limited.points[i].x, limited.points[i].y));
    }
    const auto& mesh = g_farLimit.on ? limited : bowl.mesh;
    if (!hatched) {
        set_ground_section(bowl.surface, 0, mesh, bowl.opacity * bowl.lit);
        return true;
    }
    const auto stripes = cut_straight_stripes(mesh, g_groundView);
    if (stripes.triangles.empty()) {
        // All of it is past the limit: take away the stripes it had.
        if (g_farLimit.on && bowl.material && bowl.mesh.points.size() >= 3) {
            GroundMesh nothing;
            nothing.points.assign(bowl.mesh.points.begin(), bowl.mesh.points.begin() + 3);
            nothing.strength.assign(3, 0.f);
            nothing.triangles = {0, 1, 2};
            set_ground_section(bowl.surface, 0, nothing, 0.f);
        }
        return false;
    }
    set_ground_section(bowl.surface, 0, stripes, bowl.opacity * bowl.lit);
    return true;
}

void build_ground_bowl(RC::Unreal::UObject* widget, GroundBowl& bowl,
                       const std::vector<Vector3D>& ring) {
    bowl.done = true;
    bowl.mesh = ground_mesh(ring, [widget](double x, double y) { return ground_height(widget, x, y); });
    if (bowl.mesh.triangles.empty()) return;
    SpawnParams spawn;
    spawn.context = widget;
    spawn.type = g_ground.actorClass;
    g_ground.statics->ProcessEvent(g_ground.spawn, &spawn);
    if (!spawn.result) return;
    FinishSpawnParams finish;
    finish.actor = spawn.result;
    g_ground.statics->ProcessEvent(g_ground.finish, &finish);
    bowl.actor = ground_object(spawn.result);
    if (!read_at(reinterpret_cast<std::uintptr_t>(spawn.result) + g_ground.meshOffset, bowl.surface))
        bowl.surface = nullptr;
}

// Every frame while the map is open.
void update_ground_shading(std::uintptr_t mapWidget) {
    if (!g_ground.ready) return;
    g_ground.idleTicks = 0;
    if (!shades_bowls(g_strokeStyle) || g_bowlRings.empty()) {
        remove_ground_shading("nothing to shade");
        return;
    }
    const StrokeStyle style = g_strokeStyle;
    if (!g_ground.active || g_ground.rings != g_bowlRingsVersion || g_ground.style != style) {
        remove_ground_shading("outlines or style changed");
        g_ground.rings = g_bowlRingsVersion;
        g_ground.style = style;
        g_ground.active = true;
        g_ground.frames = g_ground.cuts = 0;
        g_ground.milliseconds = g_ground.longest = 0.0;
        g_ground.next = 0;
        for (const auto& ring : g_bowlRings) {
            g_ground.bowls.emplace_back();
            g_ground.bowls.back().index = ring.index;
        }
    }
    if (!ground_object_alive(g_ground.source)) {
        auto* found = find_object(kGroundRibbon);
        g_ground.source = found ? ground_object(found) : GroundObject{};
    }
    auto* source = g_ground.source.object;
    if (!source) {
        write_status("WARNING: Ground material is not loaded; shading is painted instead.");
        remove_ground_shading("no material");
        g_ground.ready = g_groundShading = false;
        return;
    }
    if (!g_ground.changedMaterial.object) {
        auto* flag = find_flag(source->GetClassPrivate(), L"bDisableDepthTest");
        if (flag && flag->GetPropertyValueInContainer(source)) {
            g_ground.changedMaterial = ground_object(source);
            flag->SetPropertyValueInContainer(source, false);
        }
    }

    std::uintptr_t layer = 0;
    const auto highlighted = read_at(mapWidget + kMapStrokeLayerOffset, layer) && layer
        ? highlighted_trails(layer) : std::nullopt;
    const auto fixed = static_cast<std::size_t>(g_areaColour);
    const bool hatched = style == StrokeStyle::Hatched;
    const float opacity = ground_opacity();
    const auto started = std::chrono::steady_clock::now();
    const auto elapsed = [&] {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    };
    int cuts = 0;
    std::optional<std::size_t> postponed; // first bowl that has to wait for the next frame
    for (std::size_t turn = 0; turn < g_ground.bowls.size(); ++turn) {
        const std::size_t i = (g_ground.next + turn) % g_ground.bowls.size();
        auto& bowl = g_ground.bowls[i];
        auto color = bowl.color;
        if (fixed < kAreaColours.size()) {
            color = kAreaColours[fixed];
        } else if (const auto known = g_groundColours.find(bowl.index); known != g_groundColours.end()) {
            color = known->second;
        } else if (!bowl.material) {
            continue; // the game has not drawn this bowl's line yet
        }
        const float lit = highlighted && !highlighted->contains(bowl.index) ? 0.25f : 1.f;
        const bool onScreen = g_groundView.bowls.contains(bowl.index);
        // Between updates the stripes stay where they are on the ground.
        const bool redraw = !bowl.material || lit != bowl.lit ||
                            bowl.opacity != opacity || bowl.limit != g_farLimit.version ||
                            (hatched && bowl.view != g_groundView.version);
        if (redraw && (onScreen || (!hatched && !bowl.done)) && (!bowl.done || bowl.surface)) {
            if (cuts && elapsed() > kGroundBudget) {
                if (!postponed) postponed = i;
                continue;
            }
            if (!bowl.done)
                build_ground_bowl(reinterpret_cast<RC::Unreal::UObject*>(mapWidget), bowl,
                                  g_bowlRings[i].points);
            ++cuts;
            if (!bowl.surface || !ground_object_alive(bowl.actor)) continue;
            bowl.lit = lit;
            if (draw_ground_bowl(bowl, opacity) && !bowl.material) {
                DynamicMaterialParams dynamic;
                dynamic.source = source;
                bowl.surface->ProcessEvent(g_ground.material, &dynamic);
                bowl.material = dynamic.result;
                bowl.color = color;
                tint_ground_bowl(bowl);
            }
        }
        if (bowl.material && color != bowl.color && ground_object_alive(bowl.actor)) {
            bowl.color = color;
            tint_ground_bowl(bowl);
        }
    }
    if (postponed) g_ground.next = *postponed;
    if (cuts) {
        const double spent = elapsed();
        ++g_ground.frames;
        g_ground.cuts += cuts;
        g_ground.milliseconds += spent;
        g_ground.longest = std::max(g_ground.longest, spent);
        if (g_ground.frames == 20 || g_ground.frames % 300 == 0) {
            std::ostringstream line;
            line << "GROUND frames=" << g_ground.frames << " bowls_drawn=" << g_ground.cuts
                 << " on_screen=" << g_groundView.bowls.size() << " average_ms=" << std::fixed
                 << std::setprecision(1) << g_ground.milliseconds / g_ground.frames
                 << " longest_ms=" << g_ground.longest << " waiting=" << postponed.has_value();
            write_status(line.str());
        }
    }
}

// Every frame of the game. The map stops updating when it is closed.
void ground_engine_tick() {
    if (g_slider.idleTicks < 1000) ++g_slider.idleTicks;
    if (g_ground.idleTicks < 1000) ++g_ground.idleTicks;
    if (g_ground.idleTicks == 11) remove_ground_shading("map closed");
}

void resolve_ground_functions() {
    g_ground.spawn = find_function(L"/Script/Engine.GameplayStatics:BeginDeferredActorSpawnFromClass", 0x90);
    g_ground.finish = find_function(L"/Script/Engine.GameplayStatics:FinishSpawningActor", 0x80);
    g_ground.section = find_function(
        L"/Script/ProceduralMeshComponent.ProceduralMeshComponent:CreateMeshSection_LinearColor", 0x9A);
    g_ground.material = find_function(L"/Script/Engine.PrimitiveComponent:CreateDynamicMaterialInstance", 0x20);
    g_ground.color = find_function(L"/Script/Engine.MaterialInstanceDynamic:SetVectorParameterValue", 0x18);
    g_ground.height = find_function(L"/Script/SkiResortSimulator.TerrainUtils:GetHeightAtLocation", 0x1C);
    g_ground.destroy = find_function(L"/Script/Engine.Actor:K2_DestroyActor", 0);
    g_ground.statics = find_object(L"/Script/Engine.Default__GameplayStatics");
    g_ground.terrain = find_object(L"/Script/SkiResortSimulator.Default__TerrainUtils");
    g_ground.actorClass = find_class(L"/Script/SkiResortSimulator.TrailHighlightBandActor");
    g_ground.ready = g_ground.spawn && g_ground.finish && g_ground.section && g_ground.material &&
        g_ground.color && g_ground.height && g_ground.destroy && g_ground.statics && g_ground.terrain &&
        find_offset(g_ground.actorClass, L"MeshComponent", 8, g_ground.meshOffset);
    if (g_ground.ready) {
        RC::Unreal::Hook::RegisterEngineTickPostCallback(
            [](auto&, RC::Unreal::UEngine*, float, bool) { ground_engine_tick(); },
            {false, true, STR("ResortMapViewTweaks"), STR("GroundShading")});
    }
    write_status(std::string("Ground shading: ") + (g_ground.ready ? "ready" : "unavailable"));
}

// --- Map look ------------------------------------------------------------------
// The map is the live world seen by the player's camera, which can carry colour grading of
// its own. While the map is open it does, on top of the game's own grading; every setting is
// put back when the map closes. The camera's blend weight and materials are left alone:
// tilt-shift and the colour-vision filter use those.
enum LookField { kLookSaturation, kLookContrast, kLookGain, kLookHighlightGain, kLookShadowGain,
                 kLookShadowSaturation, kLookHighlights, kLookShadows, kLookDetail, kLookShadowRange, kLookFields };
struct LookValue { std::array<double, 4> v{1.0, 1.0, 1.0, 1.0}; }; // red, green, blue, all
struct LookStyle { std::array<LookValue, kLookFields> fields; };
constexpr const wchar_t* kLookNames[kLookFields] = {
    L"ColorSaturation", L"ColorContrast", L"ColorGain", L"ColorGainHighlights",
    L"ColorGainShadows", L"ColorSaturationShadows",
    L"LocalExposureHighlightContrastScale", L"LocalExposureShadowContrastScale",
    L"LocalExposureDetailStrength", L"ColorCorrectionShadowsMax"};
constexpr bool look_is_colour(int field) { return field <= kLookShadowSaturation; }
// The engine's values where the game sets none.
constexpr double look_default(int field) { return field == kLookShadowRange ? 0.09 : 1.0; }

// Brighter snow with less blue in it, and paler shadows. Painted also keeps the
// darkest tones, which are the forests and rock, dark. It takes most of the colour out
// of those, as rock in the shade is a deep blue, and tints them green.
const LookStyle kLookStyles[] = {
    {{{{{1, 1, 1, 0.90}}, {{1, 1, 1, 1.0}}, {{1.10, 1.00, 0.84, 1.9}}, {{1, 1, 1, 0.80}},
       {{1, 1, 1, 1}}, {{1, 1, 1, 1}}, {{0.80}}, {{0.60}}, {{1.0}}, {{0.09}}}}},  // bright
    {{{{{1, 1, 1, 1.15}}, {{1, 1, 1, 1.15}}, {{1.14, 1.03, 0.82, 3.0}}, {{1, 1, 1, 0.75}},
       {{0.41, 0.585, 0.50, 1.35}}, {{1, 1, 1, 0.25}}, {{0.70}}, {{0.45}}, {{0.80}}, {{0.24}}}}}, // painted
};

struct MapLook {
    struct Field {
        RC::Unreal::FBoolProperty* flag = nullptr; // "this setting is used"
        std::size_t offset = 0;
        LookValue base;                            // what the game uses
        bool wasSet = false;                       // on the camera, before the map opened
        std::array<std::byte, 32> original{};
    };
    bool ready = false;
    std::array<Field, kLookFields> fields;
    std::size_t settings = 0, pawn = 0, camera = 0; // offsets
    GroundObject held;                              // the camera being graded
    int style = 0, idleTicks = 1000;
    float level = 0.f; // 0 = the game's look, 1 = all of this mod's
    RC::Unreal::UFunction* getNight = nullptr;
    RC::Unreal::UClass* timeClass = nullptr;
    float night = 0.f;  // on the map, by the game's own measure: 0 by day, 1 at night
    int nightTicks = 0; // until it is asked again
} g_look;

float look_night() { return g_look.held.object ? g_look.night : 0.f; }
float look_strength() { return g_look.held.object ? g_look.level : 0.f; }

// --- Clear sky -----------------------------------------------------------------
// A printed piste map is always drawn on a sunny day, so the Painted look lights the map as
// at 10 am under a clear sky, or 2 pm with the button on the map. Only the picture changes:
// the game's own updates of the light and the weather effects are given a clear day to work
// from, and the real time and weather are put back before they return.
using SkyTickFn = void(__fastcall*)(std::uintptr_t controller, float deltaSeconds);
using WeatherPictureFn = void(__fastcall*)(std::uintptr_t weather);
SkyTickFn g_originalSkyTick = nullptr;
WeatherPictureFn g_originalWeatherPicture = nullptr;

// In the weather subsystem, checked against the code that uses them.
constexpr std::size_t kWeatherTimeline = 0x90, kWeatherStrength = 0xD8, kWeatherRain = 0xDC,
                      kWeatherGust = 0xE4, kWeatherAtOnce = 0xE8;
// In the controller, likewise: its colour moods for dawn, dusk and either side of a
// storm, and which of them it last picked for which half of the day.
constexpr std::size_t kSkyMoods = 0x300, kSkyMoodPick = 0x4BC;

struct ClearSky {
    bool ready = false, on = false;
    std::size_t time = 0, weather = 0;         // offsets in the controller
    std::array<std::size_t, 4> eyeSpeeds{};    // how fast the exposure adapts, by day and night
    std::size_t monthPhase = 0;                // offset in the time subsystem
    RC::Unreal::UFunction *getDays = nullptr, *getHour = nullptr;
    RC::Unreal::UClass* effectsClass = nullptr;
    std::array<std::size_t, 4> effects{};      // falling snow and rain: two components, two actors
    RC::Unreal::UFunction *setVisible = nullptr, *setHidden = nullptr;
    RC::Unreal::FBoolProperty *visible = nullptr, *hidden = nullptr;
    float realPhase = -1.f, clearPhase = 0.f;  // how far through the month
    float clearHour = 0.f;                     // the time of day that is
    float hurry = 0.f;                         // seconds of quick exposure still to go
    std::vector<std::pair<GroundObject, bool>> putAway; // and whether it is an actor
} g_sky;

// --- Painted distance -----------------------------------------------------------
// Past the edge of the resort's terrain the world is empty. With the Painted look the game's
// height fog becomes a haze the colour of a pale sky. It begins near the edge of the
// terrain, but never before the last trail or lift, as those are drawn over it. It soon
// hides everything beyond, and it thins with height, so the sky above stays the game's own
// blue.
struct SkyHaze {
    bool ready = false;
    std::size_t fog = 0, component = 0;     // offsets: the controller's fog, and what that is made of
    std::size_t brightest = 0, darkest = 0; // offsets: the controller's daytime exposure range
    enum { kDensity, kFalloff, kStart, kOpacity, kCutoff, kSettings };
    struct Setting {
        std::size_t offset = 0;
        RC::Unreal::UFunction* set = nullptr;
        float original = 0.f, wanted = 0.f;
    };
    std::array<Setting, kSettings> settings; // of the fog, and its colour:
    std::size_t colour = 0;
    RC::Unreal::UFunction *setColour = nullptr, *getLocation = nullptr;
    std::array<float, 4> originalColour{}, wantedColour{};
    GroundObject held;                       // the fog being changed
    double fogHeight = 0.0;                  // where the fog's density is measured from
    double white = 0.0;                      // the brightness that shows as white
    double edge = 0.0;                       // how far away the terrain ends, eased
    bool applying = false;
    int countdown = 0, logs = 0;
} g_haze;

// The game's actor that drives the sky, weather and fog; null if there is none.
RC::Unreal::UObject* environment_controller() {
    static GroundObject held;
    static int wait = 0; // frames until it is looked for again
    if (ground_object_alive(held)) return held.object;
    held = {};
    if (--wait > 0) return nullptr;
    wait = 30;
    if (auto* found = RC::Unreal::UObjectGlobals::FindFirstOf(STR("ClayEnvironmentController"))) {
        held = ground_object(found);
        wait = 0;
    }
    return held.object;
}

RC::Unreal::UObject* haze_fog(RC::Unreal::UObject* controller) {
    std::uintptr_t actor = 0;
    RC::Unreal::UObject* component = nullptr;
    if (!controller || !read_at(reinterpret_cast<std::uintptr_t>(controller) + g_haze.fog, actor) || !actor ||
        !read_at(actor + g_haze.component, component)) return nullptr;
    return component;
}

// Gives the fog the settings of the haze, or its own back.
void set_fog(bool haze) {
    auto* fog = g_haze.held.object;
    const auto address = reinterpret_cast<std::uintptr_t>(fog);
    for (const auto& setting : g_haze.settings) {
        float value = haze ? setting.wanted : setting.original, now = 0.f;
        if (!read_at(address + setting.offset, now) || std::abs(now - value) > std::abs(value) * 1e-4f)
            fog->ProcessEvent(setting.set, &value);
    }
    auto colour = haze ? g_haze.wantedColour : g_haze.originalColour;
    std::array<float, 4> now{};
    if (!read_at(address + g_haze.colour, now) || now != colour) fog->ProcessEvent(g_haze.setColour, colour.data());
}

void apply_haze() {
    if (g_haze.applying && g_haze.held.object && ground_object_alive(g_haze.held)) set_fog(true);
}

void release_haze() {
    g_haze.applying = false;
    g_paintedSky.on = false;
    if (!g_haze.held.object) return;
    if (ground_object_alive(g_haze.held)) set_fog(false);
    g_haze.held = {};
    g_haze.edge = 0.0;
    write_status("HAZE: the game's fog put back");
}

// How far ahead, level with the camera, the resort's terrain ends.
double terrain_edge_ahead(RC::Unreal::UObject* context, const MapCamera& camera) {
    constexpr double kStep = 2000.0, kFarthest = 4.0e6; // 20 m steps, up to 40 km
    const double length = std::hypot(camera.forward.x, camera.forward.y);
    if (length < 1e-6) return 0.0;
    const double dx = camera.forward.x / length, dy = camera.forward.y / length;
    bool onTerrain = false;
    for (double at = 0.0; at < kFarthest; at += kStep) {
        const bool ground = coarse_height(context, camera.origin.x + dx * at, camera.origin.y + dy * at).has_value();
        if (ground) onTerrain = true;
        else if (onTerrain) return at;
    }
    return onTerrain ? kFarthest : 0.0;
}

// The skyline: for each of `strips` equal strips of the view, the highest point of the
// terrain on screen. Below the view where there is none.
std::vector<double> terrain_skyline(RC::Unreal::UObject* context, const MapCamera& camera,
                                    const LabelBox& view, int strips) {
    std::vector<double> skyline(static_cast<std::size_t>(strips), view.bottom + 1.0);
    const double width = view.right - view.left;
    // Level rays fanning out from the camera. Seen from above, a level line leans across the
    // view, so the fan reaches past both sides of the screen, for the strips at the edges.
    const int rays = strips * 3 / 2;
    const double fanLeft = view.left - width * 0.25;
    for (int ray = 0; ray < rays; ++ray) {
        const double across = (fanLeft + (ray + 0.5) * width * 1.5 / rays - camera.centre.x) / camera.scale.x;
        double dx = camera.forward.x + camera.right.x * across, dy = camera.forward.y + camera.right.y * across;
        const double length = std::hypot(dx, dy);
        if (length < 1e-9) continue;
        dx /= length;
        dy /= length;
        // A step along the ray, seen from the camera.
        const double ahead = dx * camera.forward.x + dy * camera.forward.y;
        const double aside = dx * camera.right.x + dy * camera.right.y;
        const double upwards = dx * camera.up.x + dy * camera.up.y;
        const auto mark = [&](double at, double height) { // returns how high on screen
            const double z = height - camera.origin.z, depth = ahead * at + camera.forward.z * z;
            if (depth < 100.0) return std::numeric_limits<double>::infinity();
            const double x = camera.centre.x + camera.scale.x * (aside * at + camera.right.z * z) / depth;
            const double y = camera.centre.y - camera.scale.y * (upwards * at + camera.up.z * z) / depth;
            const double strip = std::floor((x - view.left) / width * strips);
            if (strip >= 0.0 && strip < strips) {
                double& highest = skyline[static_cast<std::size_t>(strip)];
                highest = std::min(highest, y);
            }
            return y;
        };
        const auto height_at = [&](double at) {
            return coarse_height(context, camera.origin.x + dx * at, camera.origin.y + dy * at);
        };
        bool onTerrain = false;
        double before = 0.0, top = std::numeric_limits<double>::infinity(), topAt = 0.0, topStep = 0.0;
        for (double at = 2000.0; at < 4.0e6; at += std::max(2000.0, at * 0.015)) {
            const auto ground = height_at(at);
            if (!ground) {
                if (!onTerrain) continue;
                // The steps are long this far away and the coarse heights stop up to a square
                // short of the terrain's edge. Close in on where it really ends.
                constexpr double kPast = 6000.0;
                const auto exact = [&](double d) {
                    return edge_height(context, camera.origin.x + dx * d, camera.origin.y + dy * d);
                };
                double on = before, off = at + kPast;
                if (exact(off) != 0.0) continue; // only a gap
                while (off - on > 300.0) {
                    const double middle = (on + off) / 2, height = exact(middle);
                    if (height != 0.0) { on = middle; mark(on, height); }
                    else off = middle;
                }
                break; // past the far edge
            }
            onTerrain = true;
            const double high = mark(at, *ground);
            if (high < top) { top = high; topAt = at; topStep = at - before; }
            before = at;
        }
        // A crest between two steps: look closer around the highest one.
        if (topStep > 2500.0 && std::isfinite(top))
            for (int k = -3; k <= 3; ++k)
                if (const double at = topAt + topStep * k / 4; k != 0)
                    if (const auto ground = height_at(at)) mark(at, *ground);
    }
    // A strip that no ray happened to reach takes the higher skyline of its nearest
    // neighbours that one did, so that the sky does not cover the terrain there.
    const auto found = skyline;
    for (int strip = 0; strip < strips; ++strip) {
        const auto seen = [&](int at) {
            return at >= 0 && at < strips && found[static_cast<std::size_t>(at)] <= view.bottom
                ? found[static_cast<std::size_t>(at)] : view.bottom + 1.0;
        };
        double& highest = skyline[static_cast<std::size_t>(strip)];
        for (int step = 1; step <= 4 && highest > view.bottom; ++step)
            highest = std::min(seen(strip - step), seen(strip + step));
    }
    return skyline;
}

// The sky is painted above the skyline, so it never covers the terrain. It reaches down
// to the terrain even below the horizon: past the terrain's edge is nothing but haze.
void update_painted_sky(std::uintptr_t mapWidget, const MapCamera& camera) {
    auto& sky = g_paintedSky;
    const auto view = map_viewport(mapWidget);
    if (!view || !read_at(mapWidget + kMapStrokeLayerOffset, sky.layer) || !sky.layer) {
        sky.on = false;
        return;
    }
    if (sky.on && camera == sky.camera && *view == sky.view) return;
    sky.camera = camera;
    sky.view = *view;
    const auto started = std::chrono::steady_clock::now();
    constexpr int kStrips = 240, kRows = 10, kColumn = kRows + 1;
    const auto skyline = terrain_skyline(reinterpret_cast<RC::Unreal::UObject*>(mapWidget), camera, *view, kStrips);
    auto &points = sky.pale.points, &deepPoints = sky.deep.points;
    if (sky.pale.indices.empty()) { // these stay the same
        for (int edge = 0; edge < kStrips; ++edge)
            for (int row = 0; row < kRows; ++row) {
                const auto a = static_cast<std::uint32_t>(edge * kColumn + row), c = a + kColumn;
                sky.pale.triangle(a, a + 1, c);
                sky.pale.triangle(a + 1, c + 1, c);
            }
        sky.deep.indices = sky.pale.indices;
        points.resize(static_cast<std::size_t>((kStrips + 1) * kColumn));
        sky.pale.strength.assign(points.size(), 1.f);
        sky.deep.strength.resize(points.size());
    }
    const double pitch = std::asin(std::clamp(camera.forward.z, -1.0, 1.0)) * kDegrees;
    std::size_t next = 0;
    for (int edge = 0; edge <= kStrips; ++edge) {
        const double x = view->left + edge * (view->right - view->left) / kStrips;
        // Between two strips the higher skyline counts, so the sky stays above both.
        const double line = std::min(skyline[static_cast<std::size_t>(std::max(edge - 1, 0))],
                                     skyline[static_cast<std::size_t>(std::min(edge, kStrips - 1))]) - 0.5;
        const double bottom = std::clamp(line, view->top, view->bottom);
        for (int row = 0; row <= kRows; ++row, ++next) {
            const double y = view->top + (bottom - view->top) * row / kRows;
            // How high above the horizon this point of the sky is.
            const double elevation = pitch + std::atan((camera.centre.y - y) / camera.scale.y) * kDegrees;
            points[next] = {x, y};
            sky.deep.strength[next] =
                static_cast<float>(std::pow(std::clamp((elevation - 2.0) / 28.0, 0.0, 1.0), 0.8));
        }
    }
    deepPoints = points;
    sky.on = true;
    if (sky.logs < 8) {
        ++sky.logs;
        const auto [highest, lowest] = std::minmax_element(skyline.begin(), skyline.end());
        std::ostringstream log;
        log << "SKY painted: skyline from " << *highest << " to " << *lowest << ", view " << view->right << "x"
            << view->bottom << ", "
            << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count() << " ms";
        write_status(log.str());
    }
}

// Every frame of the Painted look.
void update_haze(std::uintptr_t mapWidget, float deltaSeconds) {
    if (!g_haze.ready) return;
    auto* controller = environment_controller();
    auto* fog = haze_fog(controller);
    if (!fog) return release_haze();
    if (g_haze.held.object != fog || !ground_object_alive(g_haze.held)) {
        g_haze.held = ground_object(fog);
        const auto base = reinterpret_cast<std::uintptr_t>(fog);
        for (auto& setting : g_haze.settings) read_at(base + setting.offset, setting.original);
        read_at(base + g_haze.colour, g_haze.originalColour);
        Vector3D at{};
        fog->ProcessEvent(g_haze.getLocation, &at);
        g_haze.fogHeight = at.z;
        // The game's fog has no colour of its own, so the haze's brightness comes from the
        // camera's exposure: what shows as white on a clear day.
        float low = 0.f, high = 0.f;
        read_at(reinterpret_cast<std::uintptr_t>(controller) + g_haze.darkest, low);
        read_at(reinterpret_cast<std::uintptr_t>(controller) + g_haze.brightest, high);
        const double ev = std::clamp(static_cast<double>(high > low ? (low + high) / 2.f : high), -4.0, 20.0);
        g_haze.white = 1.2 * std::exp2(ev);
        std::ostringstream log;
        log << "HAZE: game fog density, falloff, start, opacity, cutoff:";
        for (const auto& setting : g_haze.settings) log << ' ' << setting.original;
        log << " colour=" << g_haze.originalColour[0] << "," << g_haze.originalColour[1] << ","
            << g_haze.originalColour[2] << " height=" << at.z << " exposure EV100 " << low << " to " << high;
        write_status(log.str());
    }
    const auto camera = map_camera(mapWidget);
    if (!camera) return;
    update_painted_sky(mapWidget, *camera);
    // The edge is looked for a few times a second and eased towards.
    auto* context = reinterpret_cast<RC::Unreal::UObject*>(mapWidget);
    const float ease = std::clamp(deltaSeconds * 4.f, 0.f, 1.f);
    if (--g_haze.countdown <= 0 || g_haze.edge <= 0.0) {
        g_haze.countdown = 6;
        const double edge = terrain_edge_ahead(context, *camera);
        if (edge > 0.0) g_haze.edge = g_haze.edge > 0.0 ? g_haze.edge + (edge - g_haze.edge) * 0.5 : edge;
    }
    if (g_haze.edge <= 0.0) return;

    // So thick that an eighth of the light gets through it over 30% of the distance to the
    // edge. It halves with every 600 m higher up.
    constexpr double kHalving = 60000.0; // cm
    const double start = std::max(g_haze.edge * 0.85, furthest_resort_point(*camera) * 1.03);
    const double perCm = 3.0 / (g_haze.edge * 0.30) * look_strength();
    const double falloff = 1.0 / kHalving;
    const double power = std::clamp(falloff * (camera->origin.z - g_haze.fogHeight), -100.0, 100.0);
    const double density = 1000.0 * perCm * std::exp2(power);
    // The light blue that the printed maps fade distant mountains into: #8CBFE3. It is a
    // little darker than the exposure's white, or it would show as almost white.
    const auto white = static_cast<float>(g_haze.white) * 0.75f;
    g_haze.wantedColour = {0.262f * white, 0.521f * white, 0.768f * white, 1.f};
    const float wanted[] = {static_cast<float>(std::min(density, 1e30)), static_cast<float>(falloff * 1000.0),
                            static_cast<float>(start), 1.f, 0.f};
    for (std::size_t i = 0; i < g_haze.settings.size(); ++i) g_haze.settings[i].wanted = wanted[i];
    g_haze.applying = true;
    apply_haze();
    if (g_haze.logs < 6 && look_strength() >= 1.f) {
        ++g_haze.logs;
        std::ostringstream log;
        log << "HAZE: edge=" << g_haze.edge / 100.0 << "m start=" << start / 100.0
            << "m camera height=" << camera->origin.z / 100.0 << "m colour=" << g_haze.wantedColour[0] << ","
            << g_haze.wantedColour[1] << "," << g_haze.wantedColour[2] << " density=" << density
            << " falloff=" << falloff * 1000.0;
        write_status(log.str());
    }
}

bool resolve_haze() {
    const std::wstring fog = L"/Script/Engine.ExponentialHeightFogComponent";
    constexpr auto kController = L"/Script/SkiResortSimulator.ClayEnvironmentController";
    constexpr const wchar_t* kNames[SkyHaze::kSettings] = {
        L"FogDensity", L"FogHeightFalloff", L"StartDistance", L"FogMaxOpacity", L"FogCutoffDistance"};
    g_haze.ready = g_world.projectionReady;
    for (std::size_t i = 0; i < g_haze.settings.size(); ++i) {
        auto& setting = g_haze.settings[i];
        setting.set = find_function((fog + L":Set" + kNames[i]).c_str(), 4);
        g_haze.ready = g_haze.ready && setting.set && find_offset(fog.c_str(), kNames[i], 4, setting.offset);
    }
    g_haze.setColour = find_function((fog + L":SetFogInscatteringColor").c_str(), 16);
    g_haze.getLocation = find_function(L"/Script/Engine.SceneComponent:K2_GetComponentLocation", 24);
    g_haze.ready = g_haze.ready && g_haze.setColour && g_haze.getLocation &&
        find_offset(fog.c_str(), L"FogInscatteringLuminance", 16, g_haze.colour) &&
        find_offset(kController, L"HeightFog", 8, g_haze.fog) &&
        find_offset(L"/Script/Engine.ExponentialHeightFog", L"Component", 8, g_haze.component) &&
        find_offset(kController, L"AutoExposureMinEV100", 4, g_haze.darkest) &&
        find_offset(kController, L"AutoExposureMaxEV100", 4, g_haze.brightest);
    return g_haze.ready;
}

// Changes a value of the game's for as long as this is in scope.
template <typename T>
struct Borrowed {
    std::uintptr_t address = 0;
    T original{};
    Borrowed(std::uintptr_t where, T value) {
        if (where && read_at(where, original) &&
            safe_copy(reinterpret_cast<void*>(where), &value, sizeof(T))) address = where;
    }
    ~Borrowed() { if (address) safe_copy(reinterpret_cast<void*>(address), &original, sizeof(T)); }
    Borrowed(const Borrowed&) = delete;
    Borrowed& operator=(const Borrowed&) = delete;
};

void __fastcall hooked_sky_tick(std::uintptr_t controller, float deltaSeconds) {
    if (!g_sky.on && g_sky.hurry <= 0.f) return g_originalSkyTick(controller, deltaSeconds);
    // The exposure catches up quickly, so that going from night to day does not dazzle.
    std::array<std::optional<Borrowed<float>>, 4> speeds;
    if (g_sky.hurry > 0.f) {
        g_sky.hurry -= std::clamp(deltaSeconds, 0.001f, 0.1f);
        for (std::size_t i = 0; i < speeds.size(); ++i)
            speeds[i].emplace(controller + g_sky.eyeSpeeds[i], 20.f);
    }
    std::uintptr_t time = 0, weather = 0;
    if (!g_sky.on || !read_at(controller + g_sky.time, time) || !time ||
        !read_at(controller + g_sky.weather, weather) || !weather)
        return g_originalSkyTick(controller, deltaSeconds);
    const Borrowed<float> phase(time + g_sky.monthPhase, g_sky.clearPhase);
    const Borrowed<float> strength(weather + kWeatherStrength, 0.f);
    const Borrowed<float> rain(weather + kWeatherRain, 0.f);
    const Borrowed<float> gust(weather + kWeatherGust, 0.f);
    // Without moods the light is plain, whatever storm has passed on the real day.
    const Borrowed<std::uintptr_t> moods(controller + kSkyMoods, 0);
    const Borrowed<std::uint64_t> pick(controller + kSkyMoodPick, ~std::uint64_t{0});
    g_originalSkyTick(controller, deltaSeconds);
    apply_haze(); // in case the game set its fog again
}

void __fastcall hooked_weather_picture(std::uintptr_t weather) {
    ArrayHeader timeline{};
    if (!g_sky.on || !read_at(weather + kWeatherTimeline, timeline) || !timeline.data || timeline.num < 1)
        return g_originalWeatherPicture(weather);
    const Borrowed<std::uint8_t> kind(timeline.data, 0); // sunny
    const Borrowed<float> strength(weather + kWeatherStrength, 0.f);
    const Borrowed<std::uint8_t> atOnce(weather + kWeatherAtOnce, 1);
    g_originalWeatherPicture(weather);
}

// Where the hour to show today is in the month. False if the sums do not agree with the game's clock.
bool find_clear_phase(std::uintptr_t mapWidget) {
    auto* time = reinterpret_cast<RC::Unreal::UObject*>(world_subsystem(mapWidget, g_look.timeClass));
    float phase = 0.f, hour = -1.f;
    std::int32_t days = 0;
    if (!time || !read_at(reinterpret_cast<std::uintptr_t>(time) + g_sky.monthPhase, phase)) return false;
    const float show = g_slider.afternoon ? 14.f : 10.f; // as far from midday
    if (phase == g_sky.realPhase && show == g_sky.clearHour) return true;
    time->ProcessEvent(g_sky.getDays, &days);
    time->ProcessEvent(g_sky.getHour, &hour);
    if (days < 1 || days > 366 || !std::isfinite(phase) || phase < 0.f || phase > 1.f) return false;
    const float date = phase * static_cast<float>(days);
    const float apart = std::fabs((date - std::floor(date)) * 24.f - hour);
    if (std::min(apart, 24.f - apart) > 0.1f) return false;
    g_sky.realPhase = phase;
    g_sky.clearPhase = (std::min(std::floor(date), static_cast<float>(days - 1)) + show / 24.f) /
                       static_cast<float>(days);
    if (show != g_sky.clearHour && g_sky.on) {
        g_sky.hurry = 1.f;
        write_status("SKY: shown as at " + std::to_string(static_cast<int>(show)) + ":00");
    }
    g_sky.clearHour = show;
    return true;
}

void show_weather_effect(const GroundObject& effect, bool actor, bool show) {
    if (actor) {
        bool hide = !show;
        effect.object->ProcessEvent(g_sky.setHidden, &hide);
    } else {
        std::array<bool, 2> params{show, true}; // and what hangs from it
        effect.object->ProcessEvent(g_sky.setVisible, params.data());
    }
}

void put_away_weather_effects(std::uintptr_t mapWidget) {
    const auto effects = world_subsystem(mapWidget, g_sky.effectsClass);
    if (!effects) return;
    for (std::size_t i = 0; i < g_sky.effects.size(); ++i) {
        const bool actor = i >= 2;
        RC::Unreal::UObject* object = nullptr;
        if (!read_at(effects + g_sky.effects[i], object) || !object) continue;
        const bool shown = actor ? !g_sky.hidden->GetPropertyValueInContainer(object)
                                 : g_sky.visible->GetPropertyValueInContainer(object);
        if (!shown) continue;
        const auto effect = ground_object(object);
        show_weather_effect(effect, actor, false);
        const bool known = std::any_of(g_sky.putAway.begin(), g_sky.putAway.end(),
                                       [&](const auto& entry) { return entry.first.object == object; });
        if (!known) g_sky.putAway.push_back({effect, actor});
    }
}

void end_clear_sky() {
    if (!g_sky.on) return;
    g_sky.on = false;
    g_sky.hurry = 1.f;
    for (const auto& [effect, actor] : g_sky.putAway)
        if (ground_object_alive(effect)) show_weather_effect(effect, actor, true);
    g_sky.putAway.clear();
    release_haze();
    write_status("SKY: real time and weather shown again");
}

// Every frame while the map is open.
void update_clear_sky(std::uintptr_t mapWidget) {
    if (!g_sky.ready || g_mapLook != 2) return end_clear_sky();
    if (!find_clear_phase(mapWidget)) {
        write_status("WARNING: The clock is not as expected; Painted keeps the real time and weather.");
        g_sky.ready = false;
        return end_clear_sky();
    }
    const bool starting = !g_sky.on;
    if (starting) {
        g_sky.on = true;
        g_sky.hurry = 1.f;
    }
    const auto before = g_sky.putAway.size();
    put_away_weather_effects(mapWidget);
    if (starting || g_sky.putAway.size() != before) {
        std::ostringstream log;
        log << "SKY: clear, phase " << g_sky.realPhase << " shown as " << g_sky.clearPhase
            << ", effects put away=" << g_sky.putAway.size();
        write_status(log.str());
    }
}

// The rest of g_sky; the hooks come after it.
bool resolve_clear_sky() {
    constexpr auto kController = L"/Script/SkiResortSimulator.ClayEnvironmentController";
    constexpr auto kTime = L"/Script/SkiResortSimulator.TimeSubsystem";
    constexpr auto kWeather = L"/Script/SkiResortSimulator.WeatherSubsystem";
    constexpr auto kEffects = L"/Script/SkiResortSimulator.WeatherEffectsSubsystem";
    std::size_t gameTime = 0, phase = 0, timeline = 0, temperature = 0;
    const bool offsets = find_offset(kController, L"CachedTimeSubsystem", 8, g_sky.time) &&
        find_offset(kController, L"CachedWeatherSubsystem", 8, g_sky.weather) &&
        find_offset(kController, L"AutoExposureSpeedUp", 4, g_sky.eyeSpeeds[0]) &&
        find_offset(kController, L"AutoExposureSpeedDown", 4, g_sky.eyeSpeeds[1]) &&
        find_offset(kController, L"AutoExposureSpeedUp_Night", 4, g_sky.eyeSpeeds[2]) &&
        find_offset(kController, L"AutoExposureSpeedDown_Night", 4, g_sky.eyeSpeeds[3]) &&
        find_offset(kTime, L"GameTime", 12, gameTime) &&
        find_offset(L"/Script/SkiResortSimulator.SimTime", L"MonthPhase", 4, phase) &&
        find_offset(kWeather, L"ForecastTimeline", 16, timeline) &&
        find_offset(kWeather, L"CurrentBaseTemperature", 4, temperature) &&
        find_offset(kEffects, L"SnowFarVFXComponent", 8, g_sky.effects[0]) &&
        find_offset(kEffects, L"RainFarVFXComponent", 8, g_sky.effects[1]) &&
        find_offset(kEffects, L"SnowDetailActor", 8, g_sky.effects[2]) &&
        find_offset(kEffects, L"RainDetailActor", 8, g_sky.effects[3]);
    g_sky.monthPhase = gameTime + phase;
    g_sky.getDays = find_function(L"/Script/SkiResortSimulator.TimeSubsystem:GetEffectiveDaysThisMonth", 4);
    g_sky.getHour = find_function(L"/Script/SkiResortSimulator.TimeSubsystem:GetTimeOfDayHours", 4);
    g_sky.setVisible = find_function(L"/Script/Engine.SceneComponent:SetVisibility", 2);
    g_sky.setHidden = find_function(L"/Script/Engine.Actor:SetActorHiddenInGame", 1);
    g_sky.visible = find_flag(find_class(L"/Script/Engine.SceneComponent"), L"bVisible");
    g_sky.hidden = find_flag(find_class(L"/Script/Engine.Actor"), L"bHidden");
    g_sky.effectsClass = find_class(kEffects);
    return offsets && timeline == kWeatherTimeline && temperature == 0x88 && g_look.ready &&
           g_look.getNight && g_sky.getDays && g_sky.getHour && g_sky.setVisible &&
           g_sky.setHidden && g_sky.visible && g_sky.hidden && g_sky.effectsClass;
}

// Steps of a twentieth: the hatching is redrawn whenever this changes.
float read_night(std::uintptr_t mapWidget) {
    if (!g_look.getNight || g_sky.on) return 0.f; // a clear sky is always by day
    auto* time = reinterpret_cast<RC::Unreal::UObject*>(world_subsystem(mapWidget, g_look.timeClass));
    if (!time) return 0.f;
    float night = 0.f;
    time->ProcessEvent(g_look.getNight, &night);
    return std::isfinite(night) ? std::round(std::clamp(night, 0.f, 1.f) * 20.f) / 20.f : 0.f;
}

std::size_t look_bytes(int field) { return look_is_colour(field) ? sizeof(LookValue) : sizeof(float); }

LookValue read_look_value(std::uintptr_t address, int field) {
    LookValue value;
    if (look_is_colour(field)) {
        read_at(address, value);
    } else {
        float single = 1.f;
        read_at(address, single);
        value.v[0] = single;
    }
    for (auto& v : value.v) if (!std::isfinite(v)) v = 1.0;
    return value;
}

// This mod's value for a setting at the current strength. Colours work on top of the game's.
LookValue look_value(int field) {
    const auto& base = g_look.fields[static_cast<std::size_t>(field)].base;
    const auto& wanted = kLookStyles[g_look.style].fields[static_cast<std::size_t>(field)];
    LookValue value;
    for (std::size_t i = 0; i < 4; ++i) {
        const double full = look_is_colour(field) ? base.v[i] * wanted.v[i] : wanted.v[i];
        value.v[i] = base.v[i] + (full - base.v[i]) * g_look.level;
    }
    return value;
}

// How much to darken colours laid on the ground, so that the look leaves them as they were.
std::array<float, 3> look_ground_tint() {
    std::array<float, 3> tint{1.f, 1.f, 1.f};
    if (!g_look.held.object) return tint;
    // Bright colours, the snow among them, are held back a little: allow for that too.
    const double held = look_value(kLookHighlightGain).v[3] /
        std::max(0.01, g_look.fields[kLookHighlightGain].base.v[3]);
    // The scene is darker at night, so the same colour would stand out more.
    const double dim = 1.0 - 0.25 * g_look.night * g_look.level;
    const auto gain = look_value(kLookGain);
    const auto& base = g_look.fields[kLookGain].base;
    for (std::size_t i = 0; i < 3; ++i) {
        const double change = held * gain.v[i] * gain.v[3] / std::max(0.01, base.v[i] * base.v[3]);
        tint[i] = static_cast<float>(dim / std::max(0.2, change));
    }
    return tint;
}

void write_look() {
    auto* container = reinterpret_cast<std::uint8_t*>(g_look.held.object) + g_look.settings;
    for (int i = 0; i < kLookFields; ++i) {
        const auto& field = g_look.fields[static_cast<std::size_t>(i)];
        if (!field.flag) continue;
        const auto value = look_value(i);
        const float single = static_cast<float>(value.v[0]);
        safe_copy(container + field.offset, look_is_colour(i) ? static_cast<const void*>(&value) : &single,
                  look_bytes(i));
        field.flag->SetPropertyValueInContainer(container, true);
    }
}

void release_look() {
    if (g_look.held.object && ground_object_alive(g_look.held)) {
        auto* container = reinterpret_cast<std::uint8_t*>(g_look.held.object) + g_look.settings;
        for (int i = 0; i < kLookFields; ++i) {
            const auto& field = g_look.fields[static_cast<std::size_t>(i)];
            if (!field.flag) continue;
            safe_copy(container + field.offset, field.original.data(), look_bytes(i));
            field.flag->SetPropertyValueInContainer(container, field.wasSet);
        }
        write_status("LOOK: camera put back");
    }
    g_look.held = {};
    g_look.level = 0.f;
}

bool hold_look_camera(std::uintptr_t mapWidget) {
    RC::Unreal::UObject *player = nullptr, *pawn = nullptr, *camera = nullptr;
    reinterpret_cast<RC::Unreal::UObject*>(mapWidget)->ProcessEvent(g_world.getOwningPlayer, &player);
    auto* pawnClass = find_class(L"/Script/SkiResortSimulator.SkiResortCameraPawn");
    if (!player || !pawnClass ||
        !read_at(reinterpret_cast<std::uintptr_t>(player) + g_look.pawn, pawn) || !pawn ||
        !pawn->IsA(pawnClass) ||
        !read_at(reinterpret_cast<std::uintptr_t>(pawn) + g_look.camera, camera) || !camera) return false;

    // The game's grading comes from the volume that its weather sets up.
    std::uintptr_t volume = 0;
    if (auto* weather = environment_controller()) {
        std::size_t held = 0, settings = 0;
        RC::Unreal::UObject* actor = nullptr;
        if (find_offset(weather->GetClassPrivate(), L"PostProcessVolume", 8, held) &&
            read_at(reinterpret_cast<std::uintptr_t>(weather) + held, actor) && actor &&
            find_offset(actor->GetClassPrivate(), L"Settings", 0, settings))
            volume = reinterpret_cast<std::uintptr_t>(actor) + settings;
    }
    const auto own = reinterpret_cast<std::uintptr_t>(camera) + g_look.settings;
    std::ostringstream log;
    log << "LOOK: camera held, volume=" << (volume != 0) << std::setprecision(3);
    for (int i = 0; i < kLookFields; ++i) {
        auto& field = g_look.fields[static_cast<std::size_t>(i)];
        field.base = {};
        field.base.v[0] = look_default(i);
        if (!field.flag) continue;
        field.wasSet = field.flag->GetPropertyValueInContainer(reinterpret_cast<void*>(own));
        if (!safe_copy(field.original.data(), reinterpret_cast<const void*>(own + field.offset),
                       look_bytes(i))) return false;
        const bool inVolume = volume && field.flag->GetPropertyValueInContainer(reinterpret_cast<void*>(volume));
        if (field.wasSet) field.base = read_look_value(own + field.offset, i);
        else if (inVolume) field.base = read_look_value(volume + field.offset, i);
        log << " | " << i << (field.wasSet ? " camera" : inVolume ? " volume" : " unset");
        for (std::size_t k = 0; k < (look_is_colour(i) ? 4u : 1u); ++k) log << ' ' << field.base.v[k];
    }
    write_status(log.str());
    g_look.held = ground_object(camera);
    g_look.nightTicks = 0;
    return true;
}

// --- Map tilt --------------------------------------------------------------------
// The map lets the camera pan and zoom but keeps the angle of the view it flew to. Here the
// mouse tilts it. The camera keeps its own pitch, yaw and roll, which it turns to in every
// frame, but the game does not say where: they are found by matching the camera's current
// angle, and only used once a small test tilt has moved the view. Each view starts at the
// game's angle.
void tilt_log(const std::string& line) {
    if (g_tilt.logs++ < 30) write_status("TILT: " + line);
}

bool game_has_focus() {
    DWORD process = 0;
    if (HWND window = GetForegroundWindow()) GetWindowThreadProcessId(window, &process);
    return process == GetCurrentProcessId();
}

double angle_gap(double a, double b) {
    const double gap = std::fmod(std::abs(a - b), 360.0);
    return std::min(gap, 360.0 - gap);
}

void update_map_tilt(std::uintptr_t mapWidget) {
    constexpr double kMostUp = 20.0, kMostDown = 15.0;
    constexpr double kFlattest = -5.0, kSteepest = -85.0;
    constexpr double kTrial = 0.5;
    struct Rotation { double pitch, yaw, roll; };
    if (!g_tilt.ready || map_left_alone() || !mapWidget) return;
    std::int32_t face = -1;
    read_at(mapWidget + kMapFaceOffset, face);
    if (face != g_tilt.face) {
        g_tilt.face = face;
        g_tilt.offset = 0.0;
    }
    constexpr double kDegreesPerPixel = 0.12;
    double input = 0.0; // degrees; more is flatter
    // Dragging with the right mouse button, as the game's camera does elsewhere.
    POINT mouse{};
    const bool dragging = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) && game_has_focus() && GetCursorPos(&mouse);
    if (dragging && g_tilt.dragging) input += (g_tilt.mouse.y - mouse.y) * kDegreesPerPixel;
    g_tilt.dragging = dragging;
    g_tilt.mouse = mouse;
    // Without input nothing changes: the camera keeps the pitch it was given.
    if (input == 0.0 && (g_tilt.confirmed || !g_tilt.field)) return;

    auto* widget = reinterpret_cast<RC::Unreal::UObject*>(mapWidget);
    RC::Unreal::UObject* player = nullptr;
    widget->ProcessEvent(g_world.getOwningPlayer, &player);
    CameraManagerParams manager{widget, 0, 0, nullptr};
    g_world.gameplay->ProcessEvent(g_world.getCameraManager, &manager);
    RC::Unreal::UObject* pawn = nullptr;
    if (player) player->ProcessEvent(g_tilt.getPawn, &pawn);
    if (!manager.result || !pawn || !pawn->IsA(g_tilt.pawnClass)) return;
    Vector3D view{}; // pitch, yaw, roll
    manager.result->ProcessEvent(g_world.getCameraRotation, &view);
    const auto address = reinterpret_cast<std::uintptr_t>(pawn);
    if (address != g_tilt.pawn) static_cast<TiltedCamera&>(g_tilt) = {address};
    const auto write_pitch = [&](double pitch) {
        return safe_copy(reinterpret_cast<void*>(address + g_tilt.field), &pitch, sizeof(pitch));
    };

    if (!g_tilt.field) {
        if (input == 0.0 || std::abs(view.x) < 1.0) return;
        constexpr std::size_t kFrom = 0x300, kTo = 0xC00;
        int matches = 0;
        for (std::size_t at = kFrom; at + sizeof(Rotation) <= kTo; at += 8) {
            Rotation r{};
            if (g_tilt.rejected.contains(at) || !read_at(address + at, r) ||
                std::abs(r.pitch - view.x) > 0.02 || angle_gap(r.yaw, view.y) > 0.02 ||
                std::abs(r.roll - view.z) > 0.02) continue;
            if (!matches++) g_tilt.field = at;
        }
        if (!g_tilt.field) {
            tilt_log("camera angle not found; pitch=" + std::to_string(view.x));
            g_tilt.ready = false; // not again until the game restarts
            return;
        }
        Rotation r{};
        read_at(address + g_tilt.field, r);
        g_tilt.trialFrom = r.pitch;
        g_tilt.trialTo = r.pitch + std::copysign(kTrial, input); // the way of the drag
        g_tilt.trialFrames = 1;
        write_pitch(g_tilt.trialTo);
        tilt_log("testing +" + hex(g_tilt.field) + " of " + std::to_string(matches) +
                 " matches, pitch=" + std::to_string(r.pitch));
        return;
    }
    Rotation r{};
    if (!read_at(address + g_tilt.field, r)) return;
    if (!g_tilt.confirmed) {
        if (std::abs(view.x - g_tilt.trialTo) < 0.05) {
            g_tilt.confirmed = true;
            g_tilt.base = g_tilt.trialFrom;
            g_tilt.offset = g_tilt.trialTo - g_tilt.trialFrom;
            g_tilt.written = r.pitch;
            tilt_log("view follows +" + hex(g_tilt.field) + " after " +
                     std::to_string(g_tilt.trialFrames) + " frames");
        } else if (++g_tilt.trialFrames > 8) {
            if (std::abs(r.pitch - g_tilt.trialTo) < 1e-9) write_pitch(g_tilt.trialFrom);
            tilt_log("view does not follow +" + hex(g_tilt.field) + "; camera pitch=" +
                     std::to_string(view.x) + " field pitch=" + std::to_string(r.pitch));
            g_tilt.rejected.insert(g_tilt.field);
            g_tilt.field = 0;
            return;
        } else {
            return;
        }
    }
    if (r.pitch != g_tilt.written) { // the game turned the camera itself: start again from there
        if (g_tilt.offset != 0.0 && g_tilt.gameMoves++ < 10)
            tilt_log("game changed pitch from " + std::to_string(g_tilt.written) + " to " +
                     std::to_string(r.pitch) + " with tilt " + std::to_string(g_tilt.offset));
        g_tilt.base = g_tilt.written = r.pitch;
        g_tilt.offset = 0.0;
        if (input == 0.0) return;
    }
    g_tilt.offset = std::clamp(g_tilt.offset + input, -kMostDown, kMostUp);
    const double pitch = std::clamp(g_tilt.base + g_tilt.offset, kSteepest, kFlattest);
    if (pitch != r.pitch && write_pitch(pitch)) g_tilt.written = pitch;
}

// --- Rock on the ground ----------------------------------------------------------
// The terrain turns from snow to rock over a wide range of slopes, and the thin snow
// between is a strong blue. Painted lets the rock begin just before the slope where
// it is complete, which leaves plain snow up to a clear edge. The value is only used
// for the picture; the game's own is put back with its other colours.
struct RockEdge {
    bool on = false, failed = false;
    float original = 0.f;
} g_rockEdge;

void set_rock_edge(bool on) {
    using namespace RC::Unreal;
    if (on == g_rockEdge.on || g_rockEdge.failed || !g_look.held.object) return;
    g_rockEdge.on = on; // also without its world: the value goes with that
    if (!ground_object_alive(g_look.held)) return;
    auto* library = find_object(L"/Script/Engine.Default__KismetMaterialLibrary");
    auto* values = find_object(L"/Game/Materials/MPC_TerrainSurface.MPC_TerrainSurface");
    auto* get = find_function(L"/Script/Engine.KismetMaterialLibrary:GetScalarParameterValue", 28);
    auto* set = find_function(L"/Script/Engine.KismetMaterialLibrary:SetScalarParameterValue", 28);
    struct Params { UObject *context, *collection; FName name; float value; };
    static_assert(offsetof(Params, value) == 24);
    if (!library || !values || !get || !set) {
        g_rockEdge = {false, true};
        write_status("WARNING: The slopes of rock were not found; Painted keeps the game's rock edges.");
        return;
    }
    const auto read = [&](const wchar_t* name) {
        Params params{g_look.held.object, values, FName(name), 0.f};
        library->ProcessEvent(get, &params);
        return params.value;
    };
    float start = g_rockEdge.original;
    if (on) {
        g_rockEdge.original = read(STR("RockSlopeStartDeg"));
        const float full = read(STR("RockSlopeFullDeg"));
        if (!(g_rockEdge.original > 0.f) || !(full > g_rockEdge.original) || !(full < 90.f)) {
            g_rockEdge = {false, true};
            write_status("WARNING: The slopes of rock are not as expected; Painted keeps the game's rock edges.");
            return;
        }
        start = full - (full - g_rockEdge.original) * 0.2f;
    }
    Params params{g_look.held.object, values, FName(STR("RockSlopeStartDeg")), start};
    library->ProcessEvent(set, &params);

    // The ground may be kept as a finished picture: have it drawn again.
    auto* redraw = find_object<UFunction>(L"/Script/Engine.RuntimeVirtualTextureComponent:Invalidate");
    std::vector<UObject*> pictures;
    UObjectGlobals::FindAllOf(STR("RuntimeVirtualTextureComponent"), pictures);
    if (redraw && parameter_bytes(redraw) <= 0x40)
        for (auto* picture : pictures) {
            struct { Vector3D origin, extent; double radius; std::uint8_t priority[8]; } everything{
                {0.0, 0.0, 0.0}, {1.0e6, 1.0e6, 1.0e6}, 1.8e6, {}};
            picture->ProcessEvent(redraw, &everything);
        }
    write_status("LOOK: rock starts at " + std::to_string(start) + " degrees, ground pictures=" +
                 std::to_string(pictures.size()));
}

// Every frame while the map is open.
void update_map_look(std::uintptr_t mapWidget, float deltaSeconds) {
    if (!g_look.ready) return;
    const bool wanted = g_mapLook > 0;
    if (g_look.held.object && !ground_object_alive(g_look.held)) {
        g_look.held = {};
        g_rockEdge.on = false; // that went with its world
    }
    if (!g_look.held.object) {
        g_look.level = 0.f;
        if (!wanted) return;
        if (!hold_look_camera(mapWidget)) {
            write_status("WARNING: The map look is unavailable: no camera.");
            g_look.ready = false;
            end_clear_sky();
            return;
        }
    }
    update_clear_sky(mapWidget);
    if (g_sky.on) update_haze(mapWidget, deltaSeconds);
    const int style = wanted ? g_mapLook - 1 : g_look.style;
    const float step = std::clamp(deltaSeconds, 0.f, 0.1f) / 0.6f;
    const float level = std::clamp(g_look.level + (wanted ? step : -step), 0.f, 1.f);
    g_look.idleTicks = 0;
    const float before = g_look.night;
    if (--g_look.nightTicks <= 0 || (g_sky.on && before > 0.f)) {
        g_look.nightTicks = 30;
        g_look.night = read_night(mapWidget);
        if (g_look.night != before) write_status("LOOK: night=" + std::to_string(g_look.night));
    }
    if (level == g_look.level && style == g_look.style && g_look.night == before && level > 0.f) return;
    g_look.level = level;
    g_look.style = style;
    set_rock_edge(g_mapLook == 2);
    if (!wanted && level <= 0.f) release_look();
    else write_look();
    for (const auto& bowl : g_ground.bowls)
        if (bowl.material && ground_object_alive(bowl.actor)) tint_ground_bowl(bowl);
}

// Every frame. Fades the look out once the map has stopped updating.
void look_engine_tick(float deltaSeconds) {
    if (g_look.idleTicks < 1000) ++g_look.idleTicks;
    if (g_look.idleTicks < 4) return;
    end_clear_sky();
    if (!g_look.held.object) return;
    set_rock_edge(false);
    g_look.level -= std::clamp(deltaSeconds, 0.001f, 0.1f) / 0.5f;
    if (g_look.level <= 0.f || !ground_object_alive(g_look.held)) release_look();
    else write_look();
}

void resolve_look() {
    auto* settings = find_object<RC::Unreal::UStruct>(L"/Script/Engine.PostProcessSettings");
    int found = 0;
    for (int i = 0; i < kLookFields; ++i) {
        auto& field = g_look.fields[static_cast<std::size_t>(i)];
        auto* flag = find_flag(settings, (std::wstring(L"bOverride_") + kLookNames[i]).c_str());
        if (!flag || !find_offset(settings, kLookNames[i], look_bytes(i), field.offset)) continue;
        field.flag = flag;
        ++found;
    }
    constexpr auto kPawn = L"/Script/SkiResortSimulator.SkiResortCameraPawn";
    g_look.ready = g_look.fields[kLookGain].flag && g_world.projectionReady &&
        find_offset(L"/Script/Engine.CameraComponent", L"PostProcessSettings",
                    static_cast<std::size_t>(settings->GetStructureSize()), g_look.settings) &&
        find_offset(L"/Script/Engine.Controller", L"Pawn", 8, g_look.pawn) &&
        find_offset(kPawn, L"FollowCamera", 8, g_look.camera);
    g_look.timeClass = find_class(L"/Script/SkiResortSimulator.TimeSubsystem");
    if (g_world.getSubsystem && g_world.subsystemLibrary)
        g_look.getNight =
            find_function(L"/Script/SkiResortSimulator.TimeSubsystem:GetAmbientNightWeight", sizeof(float));
    if (!g_look.getNight) write_status("WARNING: The map look cannot tell night from day.");
    if (g_look.ready)
        RC::Unreal::Hook::RegisterEngineTickPostCallback(
            [](auto&, RC::Unreal::UEngine*, float deltaSeconds, bool) { look_engine_tick(deltaSeconds); },
            {false, true, STR("ResortMapViewTweaks"), STR("MapLook")});
    write_status(std::string("Map look: ") + (g_look.ready ? "ready" : "unavailable") +
                 ", settings=" + std::to_string(found) + "/" + std::to_string(int{kLookFields}));
}

} // namespace

// --- Four map views ------------------------------------------------------------
// The game makes up to three views of a resort ("faces"), only from the sides its runs look
// towards, and its keys stop at either end of the list. Here the sides without a view get
// one as well, using the game's own functions to place the camera and to measure what it
// sees, and the keys go round all four.
struct MapFace {
    float azimuth = 0.f; // degrees; 90 is titled North, 180 East, 270 South, 0 West
    Vector3D position{};
    double pitch = 0.0, yaw = 0.0, roll = 0.0;
    float fieldOfView = 0.f;
    ArrayHeader items{}, hubs{}; // the trails and lifts, and the hubs, that are named on it
};
static_assert(sizeof(MapFace) == 96 && offsetof(MapFace, position) == 8 &&
              offsetof(MapFace, pitch) == 0x20 && offsetof(MapFace, fieldOfView) == 0x38 &&
              offsetof(MapFace, items) == 0x40 && offsetof(MapFace, hubs) == 0x50);

struct NativeView { const void* data; std::int32_t num; };      // TArrayView
struct NativeFunctionRef { std::uintptr_t function, object; };  // TFunctionRef
struct alignas(16) NativePose { double rotation[4]; double translation[4]; double scale[4]; };
static_assert(sizeof(NativePose) == 96);

using ComputeFacesFn = bool(__fastcall*)(std::uintptr_t content, std::uintptr_t params,
                                         const NativeFunctionRef* height, ArrayHeader* faces);
using SampleItemsFn = void(__fastcall*)(std::uintptr_t content, std::uintptr_t params,
                                        NativeFunctionRef* height, ArrayHeader* samples,
                                        ArrayHeader* lengths);
using SeenLengthsFn = void(__fastcall*)(NativeView* samples, const Vector3D* camera,
                                        std::int32_t itemCount, NativeFunctionRef* height,
                                        ArrayHeader* seen);
using FramePointsFn = void(__fastcall*)(std::uintptr_t content, NativeView* items,
                                        NativeView* hubs, std::uintptr_t params,
                                        NativeFunctionRef* height, ArrayHeader* points);
using FramePoseFn = NativePose*(__fastcall*)(NativePose* pose, NativeView* points, float azimuth,
                                             std::uintptr_t params, NativeFunctionRef* height);
using AppendFaceFn = std::uintptr_t(__fastcall*)(ArrayHeader* faces);
using GrowArrayFn = std::int32_t(__fastcall*)(std::uint32_t sizeAndAlignment, ArrayHeader* array,
                                              std::int32_t* max);
using FreeMemoryFn = void(__fastcall*)(std::uintptr_t memory);
using NextFaceFn = void(__fastcall*)(std::uintptr_t mapWidget, std::int32_t step);
using TurnBackFn = bool(__fastcall*)(std::uintptr_t uiManager, std::int32_t step);
using FindFromObjectFn = std::uintptr_t(__fastcall*)(std::uintptr_t object);

struct MapViewFunctions {
    SampleItemsFn sampleItems = nullptr;
    SeenLengthsFn seenLengths = nullptr;
    FramePointsFn framePoints = nullptr;
    FramePoseFn framePose = nullptr;
    AppendFaceFn appendFace = nullptr;
    GrowArrayFn grow = nullptr;
    FreeMemoryFn free = nullptr;
    FindFromObjectFn worldOf = nullptr, mapViewOf = nullptr;
} g_views;
ComputeFacesFn g_originalComputeFaces = nullptr;
NextFaceFn g_originalNextFace = nullptr;
TurnBackFn g_originalTurnBack = nullptr;

constexpr int kSides = 4;
constexpr const char* kSideNames[kSides] = {"North", "East", "South", "West"};

// The side the game names in the title of a view with this azimuth.
int side_of(double azimuth) {
    const double turned = std::fmod(std::fmod(azimuth - 90.0, 360.0) + 360.0, 360.0);
    return static_cast<int>(std::floor(turned / 90.0 + 0.5)) % kSides;
}

// An array that the game allocates and that has to be given back.
struct NativeArray : ArrayHeader {
    NativeArray() : ArrayHeader{} {}
    ~NativeArray() { if (data) g_views.free(data); }
    NativeArray(const NativeArray&) = delete;
    NativeArray& operator=(const NativeArray&) = delete;
};

void set_native_list(ArrayHeader& list, const std::vector<std::int32_t>& values) {
    list.num = 0;
    for (const auto value : values) {
        if (list.num == list.max) g_views.grow(0x404, &list, &list.max); // 4 bytes, aligned to 4
        reinterpret_cast<std::int32_t*>(list.data)[list.num++] = value;
    }
}

// `content`: the records of the source context.
bool add_missing_views(std::uintptr_t content, std::uintptr_t params,
                       const NativeFunctionRef* height, ArrayHeader* faces) {
    constexpr float kEnough = 0.4f; // the game's own share of a line that has to be in view
    ArrayHeader items{}, hubs{};
    if (faces->num < 1 || faces->num > kSides || !faces->data || !read_at(content, items) ||
        !read_at(content + kHubRecordsOffset - kSourceRecordsOffset, hubs) || items.num < 0 ||
        items.num > kMaxSourceRecords || hubs.num < 0 || hubs.num > 1024 || (items.num && !items.data) ||
        (hubs.num && !hubs.data)) return false;
    const auto itemCount = static_cast<std::size_t>(items.num);

    struct View {
        MapFace face;
        int slot = -1; // where the game put it, or -1 for a new one
        std::vector<std::int32_t> items, hubs;
        std::vector<float> seen;
    };
    std::array<View, kSides> views; // North, East, South, West
    std::vector<int> spare;         // places in the game's list for new views
    std::vector<MapFace> given(static_cast<std::size_t>(faces->num));
    std::memcpy(given.data(), reinterpret_cast<const void*>(faces->data), given.size() * sizeof(MapFace));
    const int firstSide = side_of(given.front().azimuth);
    for (int slot = 0; slot < faces->num; ++slot) {
        const auto& face = given[static_cast<std::size_t>(slot)];
        const auto listedItems = read_face_list(face.items, items.num);
        const auto listedHubs = read_face_list(face.hubs, hubs.num);
        if (!std::isfinite(face.azimuth) || !listedItems || !listedHubs) return false;
        auto& view = views[static_cast<std::size_t>(side_of(face.azimuth))];
        if (view.slot < 0) {
            view.slot = slot;
            view.face = face;
        } else {
            spare.push_back(slot); // two views of one side: keep the first, with all names
        }
        for (const auto& [from, to] : {std::pair{&*listedItems, &view.items},
                                       std::pair{&*listedHubs, &view.hubs}})
            for (const auto index : *from)
                if (std::find(to->begin(), to->end(), index) == to->end()) to->push_back(index);
    }

    std::vector<std::int32_t> allItems(itemCount), allHubs(static_cast<std::size_t>(hubs.num));
    std::iota(allItems.begin(), allItems.end(), 0);
    std::iota(allHubs.begin(), allHubs.end(), 0);

    // The camera of a new view looks straight from its side and takes in the whole resort.
    // The functions may change what they are given, so each gets a copy.
    {
        NativeArray points;
        auto heightRef = *height;
        NativeView itemView{allItems.data(), items.num}, hubView{allHubs.data(), hubs.num};
        g_views.framePoints(content, &itemView, &hubView, params, &heightRef, &points);
        if (points.num < 1 || !points.data) return false;
        for (int side = 0; side < kSides; ++side) {
            auto& view = views[static_cast<std::size_t>(side)];
            if (view.slot >= 0) continue;
            view.face.azimuth = static_cast<float>((90 * (side + 1)) % 360);
            NativePose pose{};
            NativeView pointView{reinterpret_cast<const void*>(points.data), points.num};
            heightRef = *height;
            g_views.framePose(&pose, &pointView, view.face.azimuth, params, &heightRef);
            const double x = pose.rotation[0], y = pose.rotation[1],
                         z = pose.rotation[2], w = pose.rotation[3];
            const double ahead[] = {1 - 2 * (y * y + z * z), 2 * (x * y + w * z), 2 * (x * z - w * y)};
            view.face.position = {pose.translation[0], pose.translation[1], pose.translation[2]};
            view.face.pitch = std::atan2(ahead[2], std::hypot(ahead[0], ahead[1])) * kDegrees;
            view.face.yaw = std::atan2(ahead[1], ahead[0]) * kDegrees;
            if (!read_at(params, view.face.fieldOfView)) return false;
            for (const double value : {view.face.position.x, view.face.position.y,
                                       view.face.position.z, view.face.pitch, view.face.yaw})
                if (!std::isfinite(value)) return false;
            if (std::abs(x * x + y * y + z * z + w * w - 1.0) > 0.01) return false;
        }
    }

    // How much of each trail and lift every view sees.
    if (itemCount) {
        NativeArray samples, lengths;
        auto heightRef = *height;
        g_views.sampleItems(content, params, &heightRef, &samples, &lengths);
        if (lengths.num != items.num || !lengths.data || samples.num < 0) return false;
        const auto* length = reinterpret_cast<const float*>(lengths.data);
        for (auto& view : views) {
            NativeArray seen;
            NativeView sampleView{reinterpret_cast<const void*>(samples.data), samples.num};
            heightRef = *height;
            g_views.seenLengths(&sampleView, &view.face.position, items.num, &heightRef, &seen);
            if (seen.num != items.num || !seen.data) return false;
            const auto* values = reinterpret_cast<const float*>(seen.data);
            view.seen.assign(values, values + seen.num);
        }
        const auto enough = [&](const View& view, std::int32_t i) {
            const auto at = static_cast<std::size_t>(i);
            return length[at] > 0.f && view.seen[at] >= kEnough * length[at];
        };
        for (auto& view : views)
            if (view.slot < 0)
                std::copy_if(allItems.begin(), allItems.end(), std::back_inserter(view.items),
                             [&](std::int32_t i) { return enough(view, i); });
        // The game names everything on one of its own views, even what hardly shows there.
        // If a new view shows it, that is where its name belongs.
        for (auto& view : views)
            if (view.slot >= 0)
                std::erase_if(view.items, [&](std::int32_t i) {
                    return !enough(view, i) && std::any_of(views.begin(), views.end(),
                        [&](const View& other) { return other.slot < 0 && enough(other, i); });
                });
    }

    // As in the game, a hub is named where one of its lifts is. One without lifts is named
    // on every new view.
    std::vector<std::optional<Guid>> lifts(itemCount);
    for (const auto i : allItems) {
        const auto record = source_record(items, i);
        std::uint8_t shape = 0xFF;
        Guid id{};
        if (read_at(record, shape) && shape == 1 && read_at(record + kSourceRecordIdOffset, id))
            lifts[static_cast<std::size_t>(i)] = id;
    }
    for (const auto hub : allHubs) {
        ArrayHeader ids{};
        if (!read_at(hub_record(hubs, hub) + kHubLiftsOffset, ids) || ids.num < 0 || ids.num > 256 ||
            (ids.num && !ids.data)) return false;
        std::vector<Guid> own(static_cast<std::size_t>(ids.num));
        if (ids.num && !safe_copy(own.data(), reinterpret_cast<const void*>(ids.data),
                                  own.size() * sizeof(Guid))) return false;
        const auto has_lift = [&](std::int32_t i) {
            const auto& lift = lifts[static_cast<std::size_t>(i)];
            return lift && std::find(own.begin(), own.end(), *lift) != own.end();
        };
        const bool anyLift = std::any_of(allItems.begin(), allItems.end(), has_lift);
        for (auto& view : views)
            if (view.slot < 0 && (!anyLift || std::any_of(view.items.begin(), view.items.end(), has_lift)))
                view.hubs.push_back(hub);
    }

    // Everything is known: change the game's list. Each place in it is used once.
    while (faces->num < kSides) {
        const int slot = faces->num;
        g_views.appendFace(faces);
        if (faces->num != slot + 1 || !faces->data) return false;
        spare.push_back(slot);
    }
    given.resize(kSides);
    std::memcpy(given.data(), reinterpret_cast<const void*>(faces->data), given.size() * sizeof(MapFace));
    std::array<MapFace, kSides> result;
    std::string report;
    for (int i = 0; i < kSides; ++i) {
        // The map opens on the first view, so that stays the one the game chose.
        const auto side = static_cast<std::size_t>((firstSide + i) % kSides);
        auto& view = views[side];
        const bool isNew = view.slot < 0;
        if (isNew) {
            view.slot = spare.back();
            spare.pop_back();
        }
        const auto& memory = given[static_cast<std::size_t>(view.slot)];
        view.face.items = memory.items;
        view.face.hubs = memory.hubs;
        set_native_list(view.face.items, view.items);
        set_native_list(view.face.hubs, view.hubs);
        result[static_cast<std::size_t>(i)] = view.face;
        std::ostringstream text;
        text << std::fixed << std::setprecision(0) << " " << kSideNames[side]
             << (isNew ? "(new" : "(game") << " azimuth=" << view.face.azimuth
             << " yaw=" << view.face.yaw << " pitch=" << view.face.pitch
             << " height=" << view.face.position.z / 100.0 << "m lines=" << view.items.size()
             << " hubs=" << view.hubs.size() << ")";
        report += text.str();
    }
    std::memcpy(reinterpret_cast<void*>(faces->data), result.data(), sizeof(result));
    write_status("VIEWS of " + std::to_string(items.num) + " lines and " +
                 std::to_string(hubs.num) + " hubs:" + report);
    return true;
}

int try_add_missing_views(std::uintptr_t content, std::uintptr_t params,
                          const NativeFunctionRef* height, ArrayHeader* faces) noexcept {
    __try {
        return add_missing_views(content, params, height, faces) ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

bool __fastcall hooked_compute_faces(std::uintptr_t content, std::uintptr_t params,
                                     const NativeFunctionRef* height, ArrayHeader* faces) {
    reload_visual_settings_if_changed(); // this is the first step when the map opens
    const bool ok = g_originalComputeFaces(content, params, height, faces);
    if (map_left_alone() || !ok || !content || !params || !height || !faces) return ok;
    const int added = try_add_missing_views(content, params, height, faces);
    if (added != 1)
        write_status(added ? "WARNING: Adding map views raised an exception; the game's own are kept."
                           : "WARNING: Map views were not added; the game's own are kept.");
    return ok;
}

// The step that goes round a list of views instead of past its end.
std::int32_t step_round(std::int32_t current, std::int32_t count, std::int32_t step) {
    if (count < 2 || count > 64 || current < 0 || current >= count) return step;
    return ((current + step) % count + count) % count - current;
}

// The map's own keys and controller buttons. Held keys do not repeat here.
void __fastcall hooked_next_face(std::uintptr_t mapWidget, std::int32_t step) {
    std::int32_t current = -1, count = 0;
    if (!map_left_alone() && read_at(mapWidget + kMapFaceOffset, current) &&
        read_at(mapWidget + kMapFaceCountOffset, count))
        step = step_round(current, count, step);
    g_originalNextFace(mapWidget, step);
}

// The same keys after leaving the map for the resort. The game runs this in every frame that
// the key is down, so only the first one counts.
bool __fastcall hooked_turn_back(std::uintptr_t uiManager, std::int32_t step) {
    if (map_left_alone()) return g_originalTurnBack(uiManager, step);
    using Clock = std::chrono::steady_clock;
    static Clock::time_point lastCall;
    static bool turned = false;
    const auto now = Clock::now();
    const bool held = now - lastCall < std::chrono::milliseconds(60);
    lastCall = now;
    if (held && turned) return true;
    std::uintptr_t world = 0, mapView = 0;
    std::int32_t current = -1, count = 0;
    if (read_at(uiManager + 0xB0, world)) { // found the way the game does
        if (!world) world = g_views.worldOf(uiManager);
        if (world) mapView = g_views.mapViewOf(world);
        if (read_at(mapView + 0xB0, current) && read_at(mapView + 0xA8, count))
            step = step_round(current, count, step);
    }
    turned = g_originalTurnBack(uiManager, step);
    return turned;
}

class ResortMapViewTweaks final : public RC::CppUserModBase {
public:
    ResortMapViewTweaks() {
        ModName = STR("ResortMapViewTweaks");
        ModVersion = STR("1.9.1");
        ModDescription = STR("Makes the Resort Map look and read more like a printed piste map");
        ModAuthors = STR("Resort Map View Tweaks project");
    }

    void on_unreal_init() override {
        if (!m_hooks.empty()) return;
        load_mod_settings();
        ResolvedNativeFunctions game;
        const bool known = resolve_native_functions(game);
        resolve_spinner_style_helper(); // for the settings menu, which does not need the map
        if (!known) {
            write_status("ERROR: The map is left as it is: its functions were not all found.");
            return;
        }
        const MH_STATUS status = MH_Initialize();
        if (status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) {
            write_status(std::string("ERROR: Nothing can be hooked: ") + MH_StatusToString(status));
            return;
        }
        m_minhookReady = true;
        if (!hook("bowl_geometry_generator", game.generator, &hooked_generator, g_originalGenerator)) return;
        hook("map_stroke_painter", game.paintLine, &hooked_paint_line, g_originalPaintLine);
        hook("map_stroke_installer", game.installMapStrokes, &hooked_install_map_strokes,
             g_originalInstallMapStrokes);
        if (!resolve_engine_layout()) {
            write_status("WARNING: The map keeps the game's labels and panels.");
            return;
        }
        if (hook("full_map_rebuild", game.fullMapRebuild, &hooked_full_map_rebuild, g_originalFullMapRebuild))
            install_map_features(game.addMapLabel);
    }

    // Called after this mod's own Lua script (Scripts/main.lua) has started.
    void on_lua_start(RC::LuaMadeSimple::Lua& lua,
                      RC::LuaMadeSimple::Lua& main_lua,
                      RC::LuaMadeSimple::Lua& async_lua,
                      RC::LuaMadeSimple::Lua* hook_lua) override {
        for (auto* state : {&lua, &main_lua, &async_lua, hook_lua})
            if (state) state->register_function("ResortMapViewTweaks_StyleSpinner", &lua_style_spinner);
    }

    ~ResortMapViewTweaks() override {
        for (auto target = m_hooks.rbegin(); target != m_hooks.rend(); ++target) {
            MH_DisableHook(*target);
            MH_RemoveHook(*target);
        }
        if (m_minhookReady) MH_Uninitialize();
    }

private:
    // Has a function of the game call `detour` instead, which can call `original`. That is
    // null if it fails.
    template <typename Function>
    bool hook(const char* name, std::uintptr_t address, Function detour, Function& original) {
        auto* target = reinterpret_cast<void*>(address);
        MH_STATUS status = MH_CreateHook(target, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(&original));
        if (status == MH_OK) {
            status = MH_EnableHook(target);
            if (status == MH_OK) {
                m_hooks.push_back(target);
                return true;
            }
            MH_RemoveHook(target);
        }
        original = nullptr;
        write_status(std::string("WARNING: Not hooked: ") + name + ", " + MH_StatusToString(status));
        return false;
    }

    // Everything that needs to follow the map's camera. Each part of it is optional.
    void install_map_features(std::uintptr_t addMapLabel) {
        std::uintptr_t camera = 0, symbol = 0;
        if (!g_originalPaintLine || !g_originalInstallMapStrokes || !resolve_along_label_functions() ||
            !resolve_unique_signature("map_camera_update",
                "48 89 5C 24 20 55 56 57 48 8D AC 24 A0 FE FF FF 48 81 EC 60 02 00 00 "
                "44 0F 29 8C 24 20 02 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 E0 00 00 00 "
                "48 8B F9 44 0F 28 C9 48 81 C1 78 05 00 00 E8",
                camera) ||
            !hook("map_camera_update", camera, &hooked_update_map_camera, g_originalUpdateMapCamera)) {
            write_status("WARNING: Only the lines and labels of bowls are changed.");
            return;
        }
        g_along.ready = true;
        resolve_world_functions();
        resolve_ground_functions();
        resolve_look();
        install_sky_hooks();
        g_groundShading = g_ground.ready; // otherwise the shading is painted on the map
        install_shading_hooks();
        install_legend_hooks();
        install_information_hooks(addMapLabel);
        install_view_hooks();
        install_slider_hook();
        // Without this one, the difficulty symbols on a line may show under a name.
        if (resolve_unique_signature("map_symbol_painter",
                "48 8B C4 48 89 58 10 48 89 78 18 55 48 8D A8 B8 FE FF FF 48 81 EC 40 02 00 00 "
                "0F 29 70 E8 0F 29 78 D8 44 0F 29 40 C8 44 0F 29 48 B8 44 0F 29 50 A8 44 0F 29 58 98 "
                "44 0F 29 60 88 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 C0 00 00 00 4C 8B 01",
                symbol))
            hook("map_symbol_painter", symbol, &hooked_paint_symbol, g_originalPaintSymbol);
    }

    // Shaded bowls: the game's area painter, called from a hook on the stroke layer's paint
    // function so that areas go underneath all lines.
    void install_shading_hooks() {
        std::uintptr_t area = 0, paint = 0;
        if (!g_world.projectionReady ||
            !resolve_unique_signature("map_area_painter",
                "4C 8B DC 55 56 41 54 41 55 41 56 49 8D 6B A8 48 81 EC 30 01 00 00 "
                "48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 45 F8 41 83 79 08 03 4D 8B F1",
                area) ||
            !resolve_unique_signature("map_layer_painter",
                "48 8B C4 4C 89 48 20 4C 89 40 18 48 89 50 10 48 89 48 08 55 53 56 57 41 55 "
                "41 56 41 57 48 8D A8 68 FE FF FF 48 81 EC 60 02 00 00 48 8B 99 38 03 00 00",
                paint)) {
            write_status("WARNING: Shaded bowls are unavailable.");
            return;
        }
        // The area painter's only call with these arguments passes its triangles to the
        // engine. Follow it and check the start of the function it calls.
        constexpr std::array<std::uint8_t, 17> kCall{0x41, 0x8B, 0xD5, 0x48, 0x89, 0x5C, 0x24, 0x28,
            0x49, 0x8B, 0xCC, 0x48, 0x89, 0x44, 0x24, 0x20, 0xE8};
        constexpr std::array<std::uint8_t, 20> kStart{0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55,
            0x41, 0x56, 0x48, 0x8D, 0x6C, 0x24, 0xF9, 0x48, 0x81, 0xEC, 0xB8, 0x00};
        std::array<std::uint8_t, 0x400> code{};
        std::array<std::uint8_t, kStart.size()> start{};
        std::uintptr_t triangles = 0;
        if (read_at(area, code)) {
            const auto call = std::search(code.begin(), code.end(), kCall.begin(), kCall.end());
            if (call != code.end())
                triangles = called_function(area + static_cast<std::size_t>(call - code.begin()) + kCall.size() - 1);
        }
        if (!read_at(triangles, start) || start != kStart ||
            !hook("triangles", triangles, &hooked_make_triangles, g_originalMakeTriangles)) {
            write_status("WARNING: Shaded bowls are unavailable: the engine's triangles were not found.");
            return;
        }
        g_paintArea = reinterpret_cast<PaintAreaFn>(area);
        if (!hook("map_area_painter", area, &hooked_paint_area, g_originalPaintArea))
            write_status("WARNING: Terrain parks will show through mountains.");
        hook("map_layer_painter", paint, &hooked_paint_stroke_layer, g_originalPaintStrokeLayer);
        // The painter's own checks of the highlighted trails: flag, entries and stride.
        g_highlightReadable = code_contains(paint, 0x400, {0x4D, 0x8D, 0x9D, 0xA8, 0x03, 0x00, 0x00}) &&
            code_contains(paint, 0x400, {0x49, 0x8B, 0x8D, 0x58, 0x03, 0x00, 0x00}) &&
            code_contains(paint, 0x400, {0x48, 0x8D, 0x04, 0x40, 0x44, 0x39, 0x04, 0x81});
        if (!g_highlightReadable)
            write_status("WARNING: Bowl areas will not fade while other trails are highlighted.");
    }

    // Legend rows for this mod's symbols. They can only be drawn with the hook on the stroke
    // layer's paint function.
    void install_legend_hooks() {
        std::uintptr_t build = 0, row = 0, sample = 0, highlight = 0;
        if (!g_originalPaintStrokeLayer ||
            !resolve_unique_signature("legend_builder",
                "4C 8B DC 55 56 49 8D AB B8 FE FF FF 48 81 EC 38 02 00 00 48 8B 05 ?? ?? ?? ?? "
                "48 33 C4 48 89 85 D0 00 00 00 48 8B F1 48 8B 89 E8 04 00 00",
                build) ||
            !resolve_unique_signature("legend_row_maker",
                "48 89 5C 24 10 48 89 6C 24 18 56 57 41 54 41 56 41 57 48 83 EC 70 "
                "48 8B 99 C0 02 00 00 48 8B F1 45 33 E4 33 C9 4C 89 A4 24 A0 00 00 00 "
                "45 0F B6 F9 4D 8B F0 48 8B EA E8",
                row) ||
            !resolve_unique_signature("legend_sample_maker",
                "48 89 5C 24 18 55 56 57 48 83 EC 30 48 8B 99 C0 02 00 00 33 ED 33 C9 "
                "48 89 6C 24 50 49 8B F0 48 8B FA E8",
                sample) ||
            // The row maker has to count its rows where this plugin expects them.
            !code_contains(row, 0x2D8, {0x8B, 0x86, 0x08, 0x05, 0x00, 0x00}) ||
            !code_contains(row, 0x2D8, {0x89, 0x8E, 0x08, 0x05, 0x00, 0x00})) {
            write_status("WARNING: Legend rows are unavailable.");
            return;
        }
        // Pointing at a row.
        if (resolve_unique_signature("legend_highlighter",
                "4C 8B DC 55 49 8D 6B A1 48 81 EC 00 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 "
                "48 89 45 E7 49 89 5B 10 49 89 73 18 48 8B F1 49 89 7B 20 48 81 C1 78 05 00 00",
                highlight)) {
            std::array<std::uint8_t, 0x400> body{};
            const auto uses = [&](std::initializer_list<std::uint8_t> bytes) {
                return code_contains(highlight, body.size(), bytes);
            };
            // The row under the mouse, the record table and the number tested for parks.
            if (read_at(highlight, body) && uses({0x48, 0x63, 0x86, 0x10, 0x05, 0x00, 0x00}) &&
                uses({0x48, 0x03, 0x57, 0x70}) && uses({0x83, 0xBA, 0x80, 0x00, 0x00, 0x00, 0x00})) {
                // The function's first call resolves the weak pointer to the records. Its
                // result is kept in rdi and tested.
                constexpr std::array<std::uint8_t, 6> kAfterCall{0x48, 0x8B, 0xF8, 0x48, 0x85, 0xC0};
                constexpr std::array<std::uint8_t, 7> kResolver{0x44, 0x8B, 0x49, 0x04, 0x45, 0x85, 0xC9};
                std::array<std::uint8_t, kResolver.size()> start{};
                const auto after = std::search(body.begin() + 5, body.end(),
                                               kAfterCall.begin(), kAfterCall.end());
                const auto resolver = after == body.end() ? 0 :
                    called_function(highlight + static_cast<std::size_t>(after - body.begin()) - 5);
                if (read_at(resolver, start) && start == kResolver)
                    g_resolveWeakObject = reinterpret_cast<ResolveWeakObjectFn>(resolver);
            }
            // The list of rows, a row's kind, and the name or line under the mouse.
            g_hubTargetReadable = uses({0x4C, 0x8B, 0x9E, 0x00, 0x05, 0x00, 0x00}) &&
                uses({0x43, 0x0F, 0xB6, 0x44, 0x93, 0x08}) &&
                uses({0x4C, 0x8D, 0xBE, 0x68, 0x05, 0x00, 0x00, 0x41, 0x80, 0x3F, 0x01}) &&
                uses({0x8B, 0x86, 0x6C, 0x05, 0x00, 0x00});
            if (!g_hubTargetReadable) write_status("WARNING: The easiest way down is unavailable.");
            if (g_resolveWeakObject)
                hook("legend_highlighter", highlight, &hooked_highlight_legend, g_originalHighlightLegend);
        }
        if (!g_originalHighlightLegend)
            write_status("WARNING: This mod's legend rows will not highlight trails.");
        g_addLegendRow = reinterpret_cast<AddLegendRowFn>(row);
        g_makeLegendSample = reinterpret_cast<MakeLegendSampleFn>(sample);
        hook("legend_builder", build, &hooked_build_legend, g_originalBuildLegend);
    }

    // The map takes every click for itself, so that dragging moves it, except on its own
    // button. The distance slider and the buttons below it need clicks as well.
    void install_slider_hook() {
        std::uintptr_t press = 0;
        std::array<std::uint8_t, 7> first{}, second{};
        g_slider.clicks = resolve_unique_signature("map_mouse_press",
                "48 89 5C 24 18 48 89 6C 24 20 56 57 41 54 41 55 41 56 48 83 EC 30 33 F6 "
                "4C 89 7C 24 68 89 74 24 60 48 8B D9 48 8B 89 D8 04 00 00 4D 8B F1 4D 8B E8 48 8B EA",
                press) &&
            // Both of its uses of the byte that says whether the map takes clicks.
            read_at(press + 0x8D, first) && read_at(press + 0x13F, second) &&
            first == std::array<std::uint8_t, 7>{0x40, 0x38, 0xB3, 0x30, 0x05, 0x00, 0x00} &&
            second == std::array<std::uint8_t, 7>{0x80, 0xBB, 0x30, 0x05, 0x00, 0x00, 0x00} &&
            hook("map_mouse_press", press, &hooked_map_mouse_press, g_originalMapMousePress);
        if (!g_slider.clicks) write_status("WARNING: The distance slider is unavailable.");
    }

    // All four map views, and keys that go round them.
    void install_view_hooks() {
        std::uintptr_t faces = 0, next = 0, back = 0;
        if (!resolve_unique_signature("map_view_faces",
                "48 89 5C 24 18 55 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 30 FE FF FF "
                "48 81 EC D0 02 00 00 44 0F 29 84 24 A0 02 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 "
                "48 89 85 80 01 00 00 45 33 F6 48 89 55 E0 44 89 74 24 58 4D 8D 61 0C 49 8B D9 "
                "48 8B F2 4C 8B E9 41 8B 51 08 49 8B F8",
                faces) ||
            !resolve_unique_signature("map_next_face",
                "41 56 48 83 EC 30 44 8B B1 E0 05 00 00 44 03 F2 0F 88 ?? ?? ?? ?? "
                "44 3B B1 DC 05 00 00 0F 8D ?? ?? ?? ?? 48 89 5C 24 40 48 8D 99 60 04 00 00",
                next) ||
            !resolve_unique_signature("map_turn_back",
                "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 83 B9 B0 00 00 00 00 8B FA "
                "48 8B F1 75 71 E8 ?? ?? ?? ?? 48 85 C0 75 67 33 DB 32 C9 48 85 DB 0F 84 99 00 00 00 "
                "03 BB B0 00 00 00 84 C9 0F 84 8B 00 00 00 85 FF 0F 88 83 00 00 00 "
                "3B BB A8 00 00 00 7D 7B",
                back)) {
            write_status("WARNING: The map keeps the game's own views.");
            return;
        }
        // The functions it uses, from its calls. The sizes it passes (a view is 96
        // bytes, a list entry 4) and a second call to the same function confirm them.
        const auto bestView = called_function(faces + 0x26F);
        std::array<std::uint8_t, 5> viewSize{}, entrySize{};
        g_views.grow = reinterpret_cast<GrowArrayFn>(called_function(faces + 0xD5));
        g_views.free = reinterpret_cast<FreeMemoryFn>(called_function(faces + 0x188));
        g_views.appendFace = reinterpret_cast<AppendFaceFn>(called_function(faces + 0x277));
        g_views.sampleItems = reinterpret_cast<SampleItemsFn>(called_function(faces + 0x378));
        g_views.framePoints = reinterpret_cast<FramePointsFn>(called_function(faces + 0x554));
        g_views.framePose = reinterpret_cast<FramePoseFn>(called_function(faces + 0xA21));
        g_views.seenLengths = bestView ? reinterpret_cast<SeenLengthsFn>(
                                             called_function(bestView + 0x21A)) : nullptr;
        g_views.worldOf = reinterpret_cast<FindFromObjectFn>(called_function(back + 0x1E));
        g_views.mapViewOf = reinterpret_cast<FindFromObjectFn>(called_function(back + 0xA6));
        if (!bestView || called_function(faces + 0x61F) != bestView ||
            called_function(bestView + 0x191) != reinterpret_cast<std::uintptr_t>(g_views.framePose) ||
            !read_at(faces + 0x126, viewSize) ||
            viewSize != std::array<std::uint8_t, 5>{0xB9, 0x60, 0x00, 0x00, 0x00} ||
            !read_at(faces + 0xC6, entrySize) ||
            entrySize != std::array<std::uint8_t, 5>{0xB9, 0x04, 0x04, 0x00, 0x00} ||
            !g_views.grow || !g_views.free || !g_views.appendFace || !g_views.sampleItems ||
            !g_views.framePoints || !g_views.framePose || !g_views.seenLengths ||
            !g_views.worldOf || !g_views.mapViewOf) {
            write_status("WARNING: The map keeps the game's own views: a function is not where expected.");
            return;
        }
        hook("map_view_faces", faces, &hooked_compute_faces, g_originalComputeFaces);
        hook("map_next_face", next, &hooked_next_face, g_originalNextFace);
        hook("map_turn_back", back, &hooked_turn_back, g_originalTurnBack);
    }

    // The clear sky of the Painted look. Without it, the map shows the real time and weather.
    void install_sky_hooks() {
        std::uintptr_t sky = 0, picture = 0;
        const auto uses = [](std::uintptr_t function, std::initializer_list<std::uint8_t> bytes) {
            return code_contains(function, 0x1800, bytes); // and the functions that follow it
        };
        g_sky.ready = resolve_clear_sky() && g_sky.time == 0x560 &&
            resolve_unique_signature("sky_tick",
                "40 53 48 81 EC 90 00 00 00 48 8B D9 E8 ?? ?? ?? ?? 48 8B CB E8 ?? ?? ?? ?? "
                "48 8B C8 E8 ?? ?? ?? ?? 84 C0 75 10 48 8B CB 48 81 C4 90 00 00 00 5B E9 ?? ?? ?? ?? "
                "48 8B 8B 60 05 00 00 48 85 C9 0F 84",
                sky) &&
            resolve_unique_signature("weather_picture",
                "40 55 57 48 81 EC 98 00 00 00 48 8B F9 E8 ?? ?? ?? ?? 48 8B E8 48 85 C0 0F 84 ?? ?? ?? ?? "
                "8B 40 0C 48 89 B4 24 90 00 00 00 33 F6 3B 05 ?? ?? ?? ?? 7D 1F",
                picture) &&
            // Where the weather keeps its strength, rain, gust, kind and "at once", and the
            // controller its moods.
            uses(sky, {0xF3, 0x0F, 0x10, 0x80, 0xD8, 0x00, 0x00, 0x00}) &&
            uses(sky, {0xF3, 0x0F, 0x10, 0x88, 0xDC, 0x00, 0x00, 0x00}) &&
            uses(sky, {0xF3, 0x0F, 0x10, 0xB0, 0xE4, 0x00, 0x00, 0x00}) &&
            uses(sky, {0x4C, 0x8B, 0x8B, 0x00, 0x03, 0x00, 0x00, 0x44, 0x8B, 0xF0, 0x4D, 0x85, 0xC9}) &&
            uses(sky, {0x44, 0x89, 0xB3, 0xBC, 0x04, 0x00, 0x00, 0x89, 0x93, 0xC0, 0x04, 0x00, 0x00}) &&
            uses(picture, {0x48, 0x8B, 0x87, 0x90, 0x00, 0x00, 0x00, 0x44, 0x0F, 0xB6, 0x38}) &&
            uses(picture, {0xF3, 0x0F, 0x10, 0xB7, 0xD8, 0x00, 0x00, 0x00}) &&
            uses(picture, {0x80, 0xBF, 0xE8, 0x00, 0x00, 0x00, 0x00}) &&
            hook("sky_tick", sky, &hooked_sky_tick, g_originalSkyTick) &&
            hook("weather_picture", picture, &hooked_weather_picture, g_originalWeatherPicture);
        if (!g_sky.ready)
            write_status("WARNING: The Painted look keeps the real time and weather.");
        else if (!resolve_haze())
            write_status("WARNING: The Painted look leaves the game's fog alone.");
    }

    // Closing times, facility symbols, altitudes and run totals. Each is optional.
    void install_information_hooks(std::uintptr_t addMapLabel) {
        std::uintptr_t lift = 0, area = 0, hour = 0, distance = 0, peak = 0;
        resolve_information_functions();
        if (!g_info.textReady) {
            write_status("WARNING: Lift times, hub symbols and run totals are unavailable.");
            return;
        }
        if (resolve_unique_signature("distance_text",
                "48 8B C4 48 89 58 10 48 89 70 18 48 89 78 20 55 41 56 41 57 48 8D 68 A1 "
                "48 81 EC E0 00 00 00 C7 45 67 00 00 00 00 48 8B F9 80 3D ?? ?? ?? ?? 02 "
                "48 8D 4D 97 0F 29 70 D8 0F 28 F1 75 65 E8",
                distance))
            g_distanceText = reinterpret_cast<DistanceTextFn>(distance);
        if (resolve_unique_signature("hour_text",
                "40 55 53 41 54 41 56 48 8D 6C 24 C1 48 81 EC A8 00 00 00 45 33 E4 F3 0F 58 C9 "
                "44 89 65 6F B8 AB AA AA 2A 4C 8B F1 F3 0F 58 0D ?? ?? ?? ?? F3 44 0F 2D C1 "
                "41 D1 F8 41 F7 E8 C1 FA 02",
                hour))
            g_hourText = reinterpret_cast<HourTextFn>(hour);
        // The call that adds a peak's altitude to the map, after its text was made.
        constexpr std::uintptr_t kAfterPeakCall = 0x61;
        if (resolve_unique_signature("peak_marker_attachment",
                "41 B8 0B 00 00 00 48 8D 85 90 00 00 00 4C 89 BD 90 00 00 00 48 89 44 24 28 "
                "48 8B 8F C0 02 00 00 F3 44 0F 11 6C 24 20 0F 29 85 80 00 00 00 E8 ?? ?? ?? ?? "
                "48 8B D0 49 8B CC E8 ?? ?? ?? ?? 4D 85 E4 0F 84 ?? ?? ?? ?? 83 7C 24 58 00 "
                "0F 84 ?? ?? ?? ?? 48 8B 8F 20 05 00 00 49 8B D4 E8 ?? ?? ?? ?? 49 8B CC E8",
                peak) &&
            hook("label_canvas_attachment", addMapLabel, &hooked_add_map_label, g_originalAddMapLabel))
            g_peakMarkerReturn = peak + kAfterPeakCall;
        // Hub symbols need the lift hook too: it finds the game's symbol font.
        const bool lifts = resolve_unique_signature("lift_label_maker",
                "40 55 53 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 B8 48 81 EC 48 01 00 00 "
                "48 8B 99 C0 02 00 00 4C 8B F1 45 33 ED 33 C9 4C 89 AD 90 00 00 00 45 0F B6 E0 "
                "4C 8B FA E8",
                lift) &&
            hook("lift_label_maker", lift, &hooked_make_lift_label, g_originalMakeLiftLabel);
        const bool hubs = lifts && resolve_unique_signature("area_label_maker",
                "40 55 53 56 57 41 54 41 56 41 57 48 8D 6C 24 D0 48 81 EC 30 01 00 00 "
                "48 8B 99 C0 02 00 00 48 8B F9 45 33 E4 33 C9 4C 89 65 70 4D 8B F0 48 8B F2 E8",
                area) &&
            hook("area_label_maker", area, &hooked_make_hub_label, g_originalMakeHubLabel);
        const auto state = [](bool ok) { return ok ? "ready" : "unavailable"; };
        write_status(std::string("Map information: lift times ") +
                     state(lifts && g_hourText && g_info.liftsReady) +
                     ", hub symbols and signs " + state(hubs && g_info.buildingsReady) +
                     ", altitudes " + state(g_peakMarkerReturn != 0) +
                     ", run totals " + state(g_distanceText && g_info.legendRows));
    }

    std::vector<void*> m_hooks; // the hooked functions, in the order they were hooked
    bool m_minhookReady = false;
};

extern "C" {
    __declspec(dllexport) RC::CppUserModBase* start_mod() {
        return new ResortMapViewTweaks();
    }
    __declspec(dllexport) void uninstall_mod(RC::CppUserModBase* mod) {
        delete mod;
    }
}
