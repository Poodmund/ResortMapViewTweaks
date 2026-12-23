// SPDX-License-Identifier: 0BSD
// Ski-E-O ResortMapViewTweaks v1.8.0
// Customises bowl centreline strokes and name labels in the Resort Map view.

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
#include <cstddef>
#include <iterator>
#include <initializer_list>
#include <atomic>
#include <cctype>
#include <chrono>
#include <limits>
#include <map>
#include <vector>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <mutex>
#include <string>
#include <deque>
#include <set>
#include <unordered_set>
#include <unordered_map>
#include <numeric>
#include <queue>
#include <optional>
#include <functional>
#include <utility>
#include <cwctype>

namespace {

// Native function addresses are resolved by scanning executable code at runtime.
// The scan never interprets a non-unique or missing pattern as a valid address.
struct ResolvedNativeFunctions {
    std::uintptr_t generator = 0;
    std::uintptr_t paintLine = 0;
    std::uintptr_t installMapStrokes = 0;
    std::uintptr_t fullMapRebuild = 0;
    std::uintptr_t addMapLabel = 0;
};
ResolvedNativeFunctions g_nativeFunctions{};

// Executable code spans of skieogame.exe, captured during signature resolution.
struct CodeSpan { const std::uint8_t* start; std::size_t length; };
std::vector<CodeSpan> g_codeSpans;
std::uintptr_t g_moduleBase = 0;

// Settings-menu spinner styling (CL9750). When the game's Settings panels
// create a USpinnerOptionRow, they copy two non-reflected palette flags from
// the menu and then run a native style helper that builds the blue (title
// screen) or gold (in-game) carousel styles. The Lua UI calls into this DLL so
// its inserted spinners receive exactly the same treatment.
constexpr std::size_t kSpinnerPaletteFlagOffset = 0x1a10;  // USkiComboBoxString
constexpr std::size_t kSpinnerRowFlagOffset = 0x1f90;      // USpinnerOptionRow
constexpr std::size_t kSpinnerRowMinimumSize = 0x1f98;
using SpinnerStyleFn = void(__fastcall*)(std::uintptr_t spinner);
SpinnerStyleFn g_spinnerStyle = nullptr;
RC::Unreal::UClass* g_spinnerRowClass = nullptr;
std::atomic<unsigned int> g_spinnerStyleCalls{0};

constexpr int kMaxSourceRecords = 512;
// CL9750 geometry record (144 bytes): shape +0x00, points TArray +0x18,
// closed flag +0x28, label-anchor FVector +0x30 (new in CL9750), name FText +0x48.
// CL8239 used a 120-byte record with the name FText at +0x30.
constexpr std::size_t kSourceRecordBytes = 144;
constexpr std::size_t kSourceRecordNameOffset = 0x48;
constexpr std::size_t kSourceRecordDifficultyOffset = 0x58;
constexpr std::size_t kSourceContextBytes = 192; // read by generator through +176
// Native map-widget fields (CL9750; each moved +8 from CL8239).
constexpr std::uintptr_t kMapLabelCanvasOffset = 0x520;   // CL8239: 0x518
constexpr std::uintptr_t kMapStrokeLayerOffset = 0x528;   // CL8239: 0x520
constexpr std::uintptr_t kMapPlacedLabelsOffset = 0x538;  // CL8239: 0x530
constexpr int kMaxCenterlineBowlPoints = 512;
constexpr int kCenterlineSlices = 32;

std::atomic<unsigned int> g_mapCalls{0};

// Dashed strokes use the game's native map-line painter.
// Default: 7 Slate-local units of ink, followed by 15 units of space.
enum class StrokeStyle { Solid, Dashed, Hidden, SoftShaded, Hatched };
enum class TextStyle { Default, Inverted, WhitePlate };
std::atomic<TextStyle> g_textStyle{TextStyle::Default};
// These FLinearColor values correspond to gamma-corrected sRGB values.
// The user-facing INI uses ordinary #RRGGBB hex RGB, NOT linear floats.
std::array<float, 4> g_lightColor{1.f, 1.f, 1.f, 1.f}; // #FFFFFF, as the game's lift names
std::array<float, 4> g_darkColor{0.019382f, 0.019382f, 0.024158f, 1.f}; // #26262B
std::string g_lightHex = "#FFFFFF";
std::string g_darkHex = "#26262B";
std::filesystem::path g_modDirectory;
std::atomic<bool> g_debugEnabled{false}; // Never write logs unless INI debug=true.
// Use native geometry IDs for bowl labels by default. Name matching is
// available as an alternate mode when id_label_style=false.
bool g_idLabelStyleEnabled = true;
std::atomic<unsigned int> g_idLabelStylePasses{0};
std::atomic<unsigned int> g_labelPasses{0};
std::atomic<unsigned int> g_hiddenStrokeCalls{0};
std::mutex g_plateMutex;
std::unordered_map<std::uintptr_t, std::uintptr_t> g_platedTextBlocks; // TextBlock -> the inner UBorder
std::atomic<std::uintptr_t> g_plateCanvas{0};
std::atomic<std::uintptr_t> g_activeLabelCanvas{0}; // Map label panel for pre-attachment hook.
// Capture only during a native full-map rebuild, and release immediately
// after the ID styling pass. These indexes come from game-supplied UWidgets;
// native placement handles are never dereferenced as pointers.
std::atomic<bool> g_captureMapAttachments{false};
std::mutex g_mapAttachmentMutex;
std::unordered_map<std::uint32_t, std::uintptr_t> g_mapAttachmentByObjectIndex;
std::atomic<unsigned int> g_preparedLabelCount{0};

// Bowl names are read only when name-based identification is selected.
// Native ID mode does not require name scanning or text-based identification.
std::mutex g_bowlNamesMutex;
std::unordered_set<std::wstring> g_bowlNames;
std::atomic<unsigned int> g_bowlNamesUpdates{0};
// Defer hiding installed strokes until native label positioning is complete.
// The full-map rebuild hook also styles labels that are generated late.
using FullMapRebuildFn = double(__fastcall*)(std::uintptr_t,
                                             std::uintptr_t,
                                             std::uintptr_t);
FullMapRebuildFn g_originalFullMapRebuild = nullptr;
void* g_fullMapRebuildAddress = nullptr;
// The map-label attachment helper captures live widget identities for
// ID matching, or applies preliminary text styling in name-matching mode.
using AddMapLabelFn = std::uintptr_t(__fastcall*)(std::uintptr_t panel, std::uintptr_t child);
AddMapLabelFn g_originalAddMapLabel = nullptr;
void* g_addMapLabelAddress = nullptr;
using InstallMapStrokesFn = std::uintptr_t(__fastcall*)(std::uintptr_t mapWidget,
                                                        std::uintptr_t generatedStrokes);
InstallMapStrokesFn g_originalInstallMapStrokes = nullptr;
void* g_installMapStrokesAddress = nullptr;
RC::Unreal::UClass* g_textBlockClass = nullptr;
RC::Unreal::UClass* g_panelWidgetClass = nullptr;
RC::Unreal::UClass* g_userWidgetClass = nullptr;
RC::Unreal::UClass* g_richTextBlockClass = nullptr;
RC::Unreal::UClass* g_canvasPanelClass = nullptr;
RC::Unreal::UClass* g_canvasSlotClass = nullptr;
RC::Unreal::UClass* g_borderClass = nullptr;
RC::Unreal::UClass* g_contentWidgetClass = nullptr;
RC::Unreal::UFunction* g_getParentFn = nullptr;
RC::Unreal::UFunction* g_canvasAddChildFn = nullptr;
RC::Unreal::UFunction* g_borderSetContentFn = nullptr;
RC::Unreal::UFunction* g_borderSetBrushFn = nullptr;
RC::Unreal::UFunction* g_borderSetPaddingFn = nullptr;
RC::Unreal::UFunction* g_contentSetContentFn = nullptr;
RC::Unreal::UFunction* g_panelRemoveChildFn = nullptr;
RC::Unreal::UFunction* g_canvasSlotSetLayoutFn = nullptr;
RC::Unreal::UFunction* g_canvasSlotSetAutoSizeFn = nullptr;
RC::Unreal::UFunction* g_canvasSlotSetZOrderFn = nullptr;
RC::Unreal::UFunction* g_setFontFn = nullptr;
RC::Unreal::UFunction* g_setColorFn = nullptr;
RC::Unreal::UFunction* g_getChildrenCountFn = nullptr;
RC::Unreal::UFunction* g_getChildAtFn = nullptr;

// Engine (UMG/Slate) layouts used by label styling. They are read from the
// game's reflection data at startup instead of being hard-coded, and label
// styling stays off unless every lookup and parameter-size check passes.
struct EngineLayout {
    bool ready = false;
    std::size_t userWidgetTree = 0;     // UUserWidget::WidgetTree
    std::size_t widgetTreeRoot = 0;     // UWidgetTree::RootWidget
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
std::atomic<StrokeStyle> g_strokeStyle{StrokeStyle::Hatched};
std::atomic<int> g_trailNamePosition{2}; // 0 = default, 1 = along trail, 2 = curved
constexpr int kNamesCurved = 2;
std::atomic<double> g_dashLength{7.0};
std::atomic<double> g_gapLength{15.0};
constexpr int kMaximumDashesPerStroke = 256;
std::array<std::atomic<std::uint64_t>, 8> g_bowlIndexBits{};
std::atomic<std::uintptr_t> g_mapStrokeLayer{0};
std::atomic<unsigned int> g_dashedStrokes{0};

// Parameters 1-5 are integer/pointer ABI slots. Parameters 6-7 are floats
// and live in stack slots under the Win64 calling convention. The original
// line painter is called via the MinHook trampoline with the same arguments.
using PaintLineFn = void(__fastcall*)(std::uintptr_t, std::uintptr_t,
                                       std::uintptr_t, std::uintptr_t,
                                       std::uintptr_t, float, float, unsigned char);
PaintLineFn g_originalPaintLine = nullptr;
void* g_paintLineAddress = nullptr;

struct Vector2D { double x, y; };
static_assert(sizeof(Vector2D) == 16);

void publish_bowl_indices(const std::array<std::uint64_t, 8>& bits) {
    for (std::size_t i = 0; i < bits.size(); ++i) {
        g_bowlIndexBits[i].store(bits[i], std::memory_order_release);
    }
}

bool index_is_replaced_bowl(std::int32_t index) {
    if (index < 0 || index >= kMaxSourceRecords) return false;
    return (g_bowlIndexBits[static_cast<std::size_t>(index) / 64].load(
                std::memory_order_acquire) &
            (1ULL << (static_cast<std::size_t>(index) % 64))) != 0;
}

// Native geometry-generator ABI: four arguments. Do not reuse this
// function type for other native entry points.
using GeneratorFn = unsigned char(__fastcall*)(std::uintptr_t mapWidget,
                                                std::uintptr_t sourceContext,
                                                unsigned char rebuildMode,
                                                std::uintptr_t output);

GeneratorFn g_original = nullptr;
void* g_hookAddress = nullptr;
std::mutex g_logMutex;

struct ArrayHeader {
    std::uintptr_t data;
    std::int32_t num;
    std::int32_t max;
};
static_assert(sizeof(ArrayHeader) == 16);

struct Vector3D {
    double x, y, z;
};
static_assert(sizeof(Vector3D) == 24);

// Use a separate SEH-only helper to avoid unwinding C++ objects through __try.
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
    if (!g_debugEnabled.load(std::memory_order_relaxed)) return;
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

// Find functions in executable PE code sections only. RIP-relative addresses
// and branch destinations are wildcarded. Data layouts are checked separately.
struct SignatureByte { std::uint8_t value; bool wildcard; };

bool parse_code_signature(const char* pattern, std::vector<SignatureByte>& result) {
    if (!pattern) return false;
    std::istringstream in(pattern);
    std::string token;
    const auto nibble = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
        return -1;
    };
    while (in >> token) {
        if (token == "??") {
            result.push_back({0, true});
        } else if (token.size() == 2) {
            const int hi = nibble(token[0]);
            const int lo = nibble(token[1]);
            if (hi < 0 || lo < 0) return false;
            result.push_back({static_cast<std::uint8_t>((hi << 4) | lo), false});
        } else {
            return false;
        }
    }
    return result.size() >= 16 && !result.front().wildcard;
}

// Require one executable-code match across all sections. Use memchr to
// locate the signature's first byte, then verify the full byte pattern.
bool resolve_unique_signature(const char* name, const char* pattern,
                              const std::vector<CodeSpan>& spans,
                              std::uintptr_t moduleBase, std::uintptr_t& address) {
    std::vector<SignatureByte> signature;
    if (!parse_code_signature(pattern, signature)) {
        write_status(std::string("ERROR: Invalid signature: ") + name);
        return false;
    }
    unsigned matches = 0;
    const std::uint8_t* located = nullptr;
    for (const auto& span : spans) {
        if (span.length < signature.size()) continue;
        const auto* cursor = span.start;
        const auto* last = span.start + (span.length - signature.size());
        while (cursor <= last) {
            const auto bytesRemaining = static_cast<std::size_t>(last - cursor) + 1;
            const auto* at = static_cast<const std::uint8_t*>(
                std::memchr(cursor, signature.front().value, bytesRemaining));
            if (!at) break;
            bool matched = true;
            for (std::size_t i = 1; i < signature.size(); ++i) {
                if (!signature[i].wildcard && at[i] != signature[i].value) {
                    matched = false;
                    break;
                }
            }
            if (matched) {
                ++matches;
                located = at;
                if (matches > 1) break;
            }
            cursor = at + 1;
        }
        if (matches > 1) break;
    }
    if (matches != 1 || !is_executable_address(located)) {
        write_status(std::string("ERROR: Signature ") + name +
                     " did not resolve uniquely/executably; matches=" +
                     std::to_string(matches) + ". No hooks installed.");
        return false;
    }
    address = reinterpret_cast<std::uintptr_t>(located);
    write_status(std::string("Resolved ") + name + " at RVA=0x" + [&]() {
        std::ostringstream ss;
        ss << std::hex << (address - moduleBase);
        return ss.str();
    }());
    return true;
}

// Check instruction evidence for required offsets and record strides before
// installing hooks. A passing result is not a complete ABI/layout guarantee;
// compiler changes can reject a compatible build or miss other layout changes.
std::atomic<bool> g_faceListsKnown{false}; // the label lists of the map's faces are where expected

bool validate_native_layout_evidence(const ResolvedNativeFunctions& f) {
    int passed = 0;
    const auto require = [&](const char* name, std::uintptr_t address,
                             std::size_t window,
                             std::initializer_list<std::uint8_t> bytes) -> bool {
        if (!address || bytes.size() < 3 || window > 0x2000) return false;
        std::vector<std::uint8_t> code(window);
        if (!safe_copy(code.data(), reinterpret_cast<const void*>(address), code.size()) ||
            std::search(code.begin(), code.end(), bytes.begin(), bytes.end()) == code.end()) {
            write_status(std::string("ERROR: Native layout evidence missing: ") + name +
                         ". No hooks installed; please recheck this game update.");
            return false;
        }
        ++passed;
        return true;
    };
    // Geometry source records: table offset, stride, points, and closed flag.
    // Stride 144 = lea rcx,[rax+rax*8]; shl rcx,4.
    if (!require("source_context+0x70", f.generator, 0x580, {0x4C,0x8D,0x6B,0x70}) ||
        !require("geometry_stride_144", f.generator, 0x580,
                 {0x48,0x8D,0x0C,0xC0,0x8B,0x46,0x08,0x48,0xC1,0xE1,0x04}) ||
        !require("geometry_points+0x18", f.generator, 0x580, {0x49,0x8B,0x7D,0x18}) ||
        !require("geometry_closed+0x28", f.generator, 0x580, {0x41,0x80,0x7D,0x28,0x00}))
        return false;
    // Map rebuild: label canvas, placement records, geometry stride and name field.
    if (!require("LabelCanvas+0x520", f.fullMapRebuild, 0x380, {0x49,0x8B,0x8D,0x20,0x05,0x00,0x00}) ||
        !require("placement_array+0x538", f.fullMapRebuild, 0x380, {0x4D,0x8D,0x8D,0x38,0x05,0x00,0x00}) ||
        !require("placement_stride_104", f.fullMapRebuild, 0x380, {0xB9,0x68,0x00,0x00,0x00}) ||
        !require("rebuild_geometry_stride_144", f.fullMapRebuild, 0x380,
                 {0x48,0x8D,0x0C,0xC0,0x48,0x03,0xC9}) ||
        // lea rax,[rbx+8]; lea rcx,[rbx+0x48] -> FText::ToString on each record.
        !require("geometry_name+0x48", f.fullMapRebuild, 0x1000,
                 {0x48,0x8D,0x43,0x08,0x48,0x8D,0x4B,0x48}))
        return false;
    // Map stroke installer and painter: stroke layer and record layout.
    if (!require("StrokeLayer+0x528", f.installMapStrokes, 0x240, {0x49,0x8B,0x8F,0x28,0x05,0x00,0x00}) ||
        !require("installed_stroke_stride_72", f.installMapStrokes, 0x240, {0x48,0x83,0xC7,0x48}) ||
        !require("stroke_array+0x328", f.paintLine, 0x900, {0x48,0x8D,0x99,0x28,0x03,0x00,0x00}))
        return false;
    // Lists of labels per face. Only the area and lift names depend on these.
    const auto optional_require = [&](const char* name, std::uintptr_t address, std::size_t window,
                                      std::initializer_list<std::uint8_t> bytes) {
        std::vector<std::uint8_t> code(window);
        if (safe_copy(code.data(), reinterpret_cast<const void*>(address), code.size()) &&
            std::search(code.begin(), code.end(), bytes.begin(), bytes.end()) != code.end())
            return true;
        write_status(std::string("WARNING: Native layout evidence missing: ") + name +
                     ". The map keeps its own choice of hub and lift names.");
        return false;
    };
    g_faceListsKnown =
        optional_require("current_face+0xB0", f.fullMapRebuild, 0x380, {0x48,0x63,0x87,0xB0,0x00,0x00,0x00}) &&
        optional_require("faces+0xA0", f.fullMapRebuild, 0x380, {0x4C,0x03,0xB7,0xA0,0x00,0x00,0x00}) &&
        optional_require("face_items+0x40", f.fullMapRebuild, 0x1000,
                         {0x49,0x63,0x4E,0x48,0x48,0x89,0x45,0x20,0x49,0x8B,0x46,0x40}) &&
        optional_require("face_areas+0x50", f.fullMapRebuild, 0x1000, {0x4C,0x8B,0x68,0x50,0x48,0x63,0x40,0x58});
    write_status("LAYOUT native instruction evidence passed " +
                 std::to_string(passed) + "/12 checks (not a full ABI guarantee).");
    return true;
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
    std::vector<CodeSpan> spans;
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        const auto& s = firstSection[i];
        if (!(s.Characteristics & IMAGE_SCN_CNT_CODE) ||
            !(s.Characteristics & IMAGE_SCN_MEM_EXECUTE) ||
            s.VirtualAddress >= imageSize) continue;
        const std::size_t length = std::min<std::size_t>(
            s.Misc.VirtualSize ? s.Misc.VirtualSize : s.SizeOfRawData,
            imageSize - s.VirtualAddress);
        if (length >= 64) spans.push_back({base + s.VirtualAddress, length});
    }
    if (spans.empty()) {
        write_status("ERROR: Executable code sections not found.");
        return false;
    }
    // Kept for the optional Settings-spinner style helper, which is resolved
    // independently so that its absence never affects the map hooks.
    g_codeSpans = spans;
    g_moduleBase = reinterpret_cast<std::uintptr_t>(base);
    // Patterns for supported native entry points. All must resolve uniquely,
    // including functions unused by the selected display settings.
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
    for (const auto& t : targets) {
        if (!resolve_unique_signature(t.name, t.signature, spans,
                                      reinterpret_cast<std::uintptr_t>(base), *t.output))
            return false;
    }
    if (!validate_native_layout_evidence(functions)) return false;
    write_status("All native signatures and layout checks passed. PE timestamp=" +
                 std::to_string(nt->FileHeader.TimeDateStamp) +
                 ", image size=" + std::to_string(imageSize));
    // Verified build: CL10101 (CL10036 was TimeDateStamp=687338622, image size=192802816;
    // CL9963 was TimeDateStamp=3845363019, image size=192782336;
    // CL9750 was TimeDateStamp=2392827625, image size=192655360;
    // CL8239 was TimeDateStamp=2061847679, image size=190664704).
    if (nt->FileHeader.TimeDateStamp != 1980085735U || imageSize != 192823296U) {
        write_status("WARNING: Updated/unverified game build: instruction evidence passed, "
                     "but native layouts, UMG fields and hook ABI are not fully proven.");
    }
    return true;
}

// Optional: resolve the native spinner style helper used by the Settings
// panels. Failure only leaves inserted Settings spinners with Lua styling.
void resolve_spinner_style_helper() {
    if (g_codeSpans.empty()) return;
    std::uintptr_t address = 0;
    if (!resolve_unique_signature("spinner_style_helper",
            "48 89 5C 24 18 55 56 57 48 8D AC 24 B0 ED FF FF B8 50 13 00 00 "
            "E8 ?? ?? ?? ?? 48 2B E0 48 8B F9 0F 29 B4 24 40 13 00 00",
            g_codeSpans, g_moduleBase, address)) {
        write_status("WARNING: Settings spinner style helper not found; "
                     "inserted spinners keep Lua-copied styling.");
        return;
    }
    // cmp byte ptr [rdi+0x1a10],1 -> the palette flag selects blue or gold.
    std::array<std::uint8_t, 0x80> code{};
    static constexpr std::uint8_t kPaletteCheck[] = {0x80,0xBF,0x10,0x1A,0x00,0x00,0x01};
    if (!safe_copy(code.data(), reinterpret_cast<const void*>(address), code.size()) ||
        std::search(code.begin(), code.end(), std::begin(kPaletteCheck),
                    std::end(kPaletteCheck)) == code.end()) {
        write_status("WARNING: Spinner palette-flag evidence missing; native spinner styling disabled.");
        return;
    }
    g_spinnerRowClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
        nullptr, nullptr, STR("/Script/SkiResortSimulator.SpinnerOptionRow"));
    if (!g_spinnerRowClass ||
        static_cast<std::size_t>(g_spinnerRowClass->GetPropertiesSize()) < kSpinnerRowMinimumSize) {
        write_status("WARNING: SpinnerOptionRow class missing or smaller than expected; "
                     "native spinner styling disabled.");
        g_spinnerRowClass = nullptr;
        return;
    }
    g_spinnerStyle = reinterpret_cast<SpinnerStyleFn>(address);
    write_status("Settings spinner style helper ready.");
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
// Both arguments come from UObject:GetAddress() on live widgets. Each must be
// exactly a USpinnerOptionRow; the reference is the panel's own vanilla row.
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
        const auto call = g_spinnerStyleCalls.fetch_add(1, std::memory_order_relaxed) + 1;
        if (call <= 16) {
            write_status("Settings spinner style " + std::to_string(call) + ": " + reason +
                         " palette=" + std::to_string(palette) +
                         " row_flag=" + std::to_string(rowFlag));
        }
    }
    lua.set_bool(ok);
    return 1;
}

const char* line_style_name(StrokeStyle style) {
    switch (style) {
    case StrokeStyle::Solid: return "solid";
    case StrokeStyle::Dashed: return "dashed";
    case StrokeStyle::Hidden: return "hidden";
    case StrokeStyle::SoftShaded: return "soft shaded";
    case StrokeStyle::Hatched: return "hatched";
    }
    return "unknown";
}

std::string lower_trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// The colour values in the INI are sRGB hex (#RRGGBB). UMG's FLinearColor
// components are linear, so convert through the standard sRGB transfer curve.
// Hex values must NOT be truncated at '#' during INI comment parsing.
bool parse_hex_rgb(std::string input, std::array<float, 4>& output) {
    input = lower_trim(input);
    if (!input.empty() && input[0] == '#') input.erase(0, 1);
    if (input.size() != 6) return false;
    auto digit = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    std::array<float, 4> linear{0.f, 0.f, 0.f, 1.f};
    for (int i = 0; i < 3; ++i) {
        const int a = digit(input[2 * i]);
        const int b = digit(input[2 * i + 1]);
        if (a < 0 || b < 0) return false;
        const float srgb = static_cast<float>(16 * a + b) / 255.f;
        linear[static_cast<std::size_t>(i)] = srgb <= 0.04045f
            ? srgb / 12.92f
            : std::pow((srgb + 0.055f) / 1.055f, 2.4f);
    }
    output = linear;
    return true;
}

// A default configuration is written once to the mod directory. CREATE_NEW
// prevents a subsequent launch from overwriting user settings. Missing or
// unwritable configuration files do not stop the mod from using its defaults.
constexpr char kDefaultSettingsIni[] = R"INI(; ResortMapViewTweaks settings
; Generated automatically if missing. Apply visual changes in Settings > Interface.
; Other settings require a game restart.

[ResortMap]

; painted map: the mod's own look. default: the map as it is without the mod.
; custom: uses the options below, which the other two presets leave out of account.
preset = painted map

; Diagnostic logging (creates logs/ only when enabled).
debug = false

; Match bowl labels to live map widgets using native geometry identifiers.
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

enum class DefaultIniStatus { AlreadyExists, Created, Failed };

DefaultIniStatus create_default_ini_if_missing(const std::filesystem::path& path) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        return (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS)
            ? DefaultIniStatus::AlreadyExists : DefaultIniStatus::Failed;
    }
    DWORD written = 0;
    constexpr DWORD expected = static_cast<DWORD>(sizeof(kDefaultSettingsIni) - 1);
    const BOOL wrote = WriteFile(file, kDefaultSettingsIni, expected, &written, nullptr);
    CloseHandle(file);
    if (!wrote || written != expected) {
        // The file was created by this call; do not leave a partial template.
        DeleteFileW(path.c_str());
        return DefaultIniStatus::Failed;
    }
    return DefaultIniStatus::Created;
}

// One INI reader for startup and live reload, following the same rules as the
// Lua Settings UI: ';' starts a comment anywhere on a line, '#' only at the
// start of a line (so #RRGGBB colours survive), keys are read before any
// section header or inside [ResortMap], and the last assignment wins.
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

std::optional<StrokeStyle> parse_stroke_style(const std::string& value) {
    if (value == "dashed") return StrokeStyle::Dashed;
    if (value == "solid") return StrokeStyle::Solid;
    if (value == "hidden") return StrokeStyle::Hidden;
    if (value == "soft shaded") return StrokeStyle::SoftShaded;
    if (value == "hatched") return StrokeStyle::Hatched;
    return std::nullopt;
}

std::optional<TextStyle> parse_text_style(const std::string& value) {
    if (value == "default" || value == "yellow") return TextStyle::Default;
    if (value == "inverted") return TextStyle::Inverted;
    if (value == "box") return TextStyle::WhitePlate;
    return std::nullopt;
}

// The whole value must be a finite number within range (so "7abc" is invalid).
std::optional<double> parse_length(const std::string& value, double low, double high) {
    try {
        std::size_t used = 0;
        const double number = std::stod(value, &used);
        if (used != value.size() || !std::isfinite(number) ||
            number < low || number > high) return std::nullopt;
        return number;
    } catch (...) {
        return std::nullopt;
    }
}

// Piste-map options. Each has a fixed list of INI values; the index of the
// chosen value is stored in `target`. `standard` is the index of the default,
// which is also used when an older INI does not have the key.
enum : int { kMarkersDefault, kMarkersArrows, kMarkersNone };
std::atomic<int> g_nameColour{1};       // 1 = match trail
std::atomic<int> g_liftNamePosition{1}; // 1 = along lift
std::atomic<int> g_trailMarkers{kMarkersArrows};
std::atomic<int> g_ungroomedStyle{0};   // 1 = dotted
std::atomic<int> g_nightStyle{1};       // 1 = glow
std::atomic<int> g_liftTimes{1};        // 1 = shown
std::atomic<int> g_areaFacilities{1};   // 1 = shown
std::atomic<int> g_mapLook{2};          // 1 = bright, 2 = painted
std::atomic<int> g_easiestWay{1};       // 1 = shown for the hub under the mouse
std::atomic<int> g_coveredLines{1};     // 1 = hidden
std::atomic<int> g_areaColour{0};       // index into kAreaColours, or one past it: match difficulty
struct ChoiceSetting {
    const char* key;
    std::array<const char*, 7> values; // unused entries are null
    int standard;
    std::atomic<int>* target;
};
const ChoiceSetting kChoiceSettings[] = {
    {"trail_name_position", {"default", "along trail", "curved"}, kNamesCurved, &g_trailNamePosition},
    {"trail_name_colour", {"default", "match trail"}, 1, &g_nameColour},
    {"lift_name_position", {"default", "along lift"}, 1, &g_liftNamePosition},
    {"trail_markers", {"default", "arrows", "none"}, kMarkersArrows, &g_trailMarkers},
    {"ungroomed_trails", {"default", "dotted"}, 0, &g_ungroomedStyle},
    {"night_skiing", {"default", "glow"}, 1, &g_nightStyle},
    {"last_lift_times", {"default", "shown"}, 1, &g_liftTimes},
    {"hub_facilities", {"default", "shown"}, 1, &g_areaFacilities},
    {"easiest_way_down", {"default", "shown"}, 1, &g_easiestWay},
    {"covered_lines", {"default", "hidden"}, 1, &g_coveredLines},
    {"map_look", {"default", "bright", "painted"}, 2, &g_mapLook},
    {"bowl_area_colour", {"lemon", "sand", "violet", "pink", "teal", "white",
                          "match difficulty"}, 0, &g_areaColour},
};
constexpr std::size_t kChoiceCount = std::size(kChoiceSettings);

std::optional<int> parse_choice(const ChoiceSetting& setting, const std::string& value) {
    for (std::size_t i = 0; i < setting.values.size(); ++i)
        if (setting.values[i] && value == setting.values[i]) return static_cast<int>(i);
    return std::nullopt;
}

// The presets. Painted Map has the standard value of every option. Default leaves
// the map as the game makes it, also where this mod has no option to change.
// Custom uses the options in the INI, which the other two do not touch.
enum : int { kPresetPainted, kPresetDefault, kPresetCustom };
constexpr const char* kPresetNames[] = {"painted map", "default", "custom"};
std::atomic<int> g_preset{kPresetPainted};
bool map_left_alone() { return g_preset == kPresetDefault; }

// The distance slider: map features fade out over `width`, from `start` on. Distances
// are level ones in the direction of the view, so that a limit does not depend on
// where the camera is.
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

std::optional<int> parse_preset(const std::string& value) {
    for (int i = 0; i < static_cast<int>(std::size(kPresetNames)); ++i)
        if (value == kPresetNames[i]) return i;
    return std::nullopt;
}

// Replaces the options with those of the preset. An INI from before v1.8.0 has no
// preset: it counts as custom if any option was changed, so that nothing is lost.
void apply_preset(VisualSettings& settings, std::optional<int> preset) {
    if (!preset) {
        VisualSettings rounded = settings; // Settings shows whole numbers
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
    bool changed = g_preset.exchange(settings.preset) != settings.preset;
    changed |= g_strokeStyle.exchange(settings.stroke) != settings.stroke;
    changed |= g_textStyle.exchange(settings.text) != settings.text;
    changed |= g_dashLength.exchange(settings.dash) != settings.dash;
    changed |= g_gapLength.exchange(settings.gap) != settings.gap;
    for (std::size_t i = 0; i < kChoiceCount; ++i)
        changed |= kChoiceSettings[i].target->exchange(settings.choices[i]) != settings.choices[i];
    return changed;
}

std::string describe_choices() {
    std::string text;
    for (const auto& setting : kChoiceSettings)
        text += std::string(", ") + setting.key + "=" +
                setting.values[static_cast<std::size_t>(setting.target->load())];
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

constexpr double kDashMin = 3.0, kDashMax = 30.0, kGapMin = 4.0, kGapMax = 60.0;

// Load all settings at startup. The UI-controlled visual options are
// subsequently reloaded before Resort Map rebuilds if the INI changes.
void load_mod_settings() {
    VisualSettings visual;
    use_visual_settings(visual);
    g_lightColor = {1.f, 1.f, 1.f, 1.f};
    g_darkColor = {0.019382f, 0.019382f, 0.024158f, 1.f};
    g_lightHex = "#FFFFFF";
    g_darkHex = "#26262B";
    g_debugEnabled.store(false, std::memory_order_relaxed);
    g_idLabelStyleEnabled = true;
    g_modDirectory = resolve_mod_folder();
    if (g_modDirectory.empty()) {
        write_status("WARNING: Cannot locate mod folder; defaults used.");
        return;
    }
    const auto path = g_modDirectory / L"ResortMapViewTweaks.ini";
    // Before v1.4.0 the mod was called ResortMapBowlTweaks, and its folder still
    // is. Carry over an INI with the old name on first run; never overwrite.
    {
        std::error_code error;
        std::filesystem::copy_file(g_modDirectory / L"ResortMapBowlTweaks.ini",
                                   path, std::filesystem::copy_options::skip_existing, error);
    }
    const auto iniStatus = create_default_ini_if_missing(path);
    IniEntries entries;
    if (!read_ini_entries(path, entries)) {
        write_status("WARNING: Cannot read or create " + path.string() +
                     "; compiled defaults used.");
        return;
    }
    // Read debug first. Do not create the logs folder, open a log file, or
    // write anything unless it is enabled.
    if (const auto* debug = ini_value(entries, "debug"))
        g_debugEnabled.store(parse_flag(*debug).value_or(false), std::memory_order_relaxed);
    if (g_debugEnabled.load(std::memory_order_relaxed)) {
        const auto logPath = output_path(L"ResortMapViewTweaks.log");
        if (!logPath.empty()) {
            std::lock_guard<std::mutex> guard(g_logMutex);
            std::ofstream reset(logPath, std::ios::trunc);
            if (reset) reset << "ResortMapViewTweaks 1.8.0\n";
        }
        if (iniStatus == DefaultIniStatus::Created)
            write_status("Created default INI: " + path.string());
    }
    const auto warn = [](const char* key, const std::string& value, const char* expected) {
        write_status(std::string("WARNING: Invalid ") + key + " value: " + value +
                     " (expected " + expected + ")");
    };
    if (const auto* v = ini_value(entries, "id_label_style")) {
        if (const auto flag = parse_flag(*v)) g_idLabelStyleEnabled = *flag;
        else warn("id_label_style", *v, "true or false");
    }
    if (const auto* v = ini_value(entries, "lines")) {
        if (const auto style = parse_stroke_style(*v)) visual.stroke = *style;
        else warn("lines", *v, "dashed, solid, hidden, soft shaded or hatched");
    }
    if (const auto* v = ini_value(entries, "trail_name_text")) {
        if (const auto style = parse_text_style(*v)) visual.text = *style;
        else warn("trail_name_text", *v, "default, inverted or box");
    }
    for (std::size_t i = 0; i < kChoiceCount; ++i) {
        const auto& setting = kChoiceSettings[i];
        const auto* v = ini_value(entries, setting.key);
        if (!v) continue;
        if (const auto choice = parse_choice(setting, *v)) visual.choices[i] = *choice;
        else warn(setting.key, *v, "a listed value; see the README");
    }
    if (const auto* v = ini_value(entries, "dash_length")) {
        if (const auto n = parse_length(*v, kDashMin, kDashMax)) visual.dash = *n;
        else warn("dash_length", *v, "a number from 3 to 30");
    }
    if (const auto* v = ini_value(entries, "gap_length")) {
        if (const auto n = parse_length(*v, kGapMin, kGapMax)) visual.gap = *n;
        else warn("gap_length", *v, "a number from 4 to 60");
    }
    std::optional<int> preset;
    if (const auto* v = ini_value(entries, "preset")) {
        preset = parse_preset(*v);
        if (!preset) warn("preset", *v, "painted map, default or custom");
    }
    apply_preset(visual, preset);
    use_visual_settings(visual);
    for (const char* key : {"light_color", "light_colour", "dark_color", "dark_colour"}) {
        const auto* v = ini_value(entries, key);
        if (!v) continue;
        std::array<float, 4> parsed{};
        if (!parse_hex_rgb(*v, parsed)) {
            warn(key, *v, "#RRGGBB");
        } else if (key[0] == 'l') {
            g_lightColor = parsed;
            g_lightHex = *v;
        } else {
            g_darkColor = parsed;
            g_darkHex = *v;
        }
    }
    write_status("INI file: " + path.string());
    write_status(std::string("Settings: preset=") + kPresetNames[g_preset] +
                 ", lines=" + line_style_name(g_strokeStyle) +
                 ", dash=" + std::to_string(g_dashLength) +
                 ", gap=" + std::to_string(g_gapLength) +
                 ", trail_name_text=" +
                 (g_textStyle == TextStyle::Inverted ? "inverted" :
                  g_textStyle == TextStyle::WhitePlate ? "box" : "default") +
                 describe_choices() + ", light_color=" + g_lightHex + ", dark_color=" + g_darkHex +
                 ", id_label_style=" + (g_idLabelStyleEnabled ? "true" : "false") +
                 ", debug=" + (g_debugEnabled.load() ? "true" : "false"));
}

// Only the Interface-menu appearance controls are live-reloaded.
// The native map rebuild/generator entrypoints are the reload boundary;
// no background filesystem polling or writes occur here.
std::mutex g_visualReloadMutex;
std::filesystem::file_time_type g_visualIniTimestamp{};
std::uintmax_t g_visualIniBytes = 0;
bool g_visualIniStampValid = false;

bool current_ini_stamp(std::filesystem::file_time_type& timestamp,
                       std::uintmax_t& bytes) {
    if (g_modDirectory.empty()) return false;
    const auto path = g_modDirectory / L"ResortMapViewTweaks.ini";
    std::error_code error;
    timestamp = std::filesystem::last_write_time(path, error);
    if (error) return false;
    bytes = std::filesystem::file_size(path, error);
    return !error && bytes > 0 && bytes <= 262144;
}

// Read into a local snapshot. Never publish half-written or invalid UI values:
// all UI options must be present and valid, so a truncated INI cannot
// partially change the live map. Options added since v1.4.0 may be missing,
// because older INI files do not have them, but must be valid if present.
// Renaming the INI during an Apply is harmless: a temporarily missing file simply gets retried on the next map rebuild.
std::optional<VisualSettings> read_visual_settings() {
    IniEntries entries;
    if (!read_ini_entries(g_modDirectory / L"ResortMapViewTweaks.ini", entries)) return std::nullopt;
    const auto* lines = ini_value(entries, "lines");
    const auto* text = ini_value(entries, "trail_name_text");
    const auto* dashText = ini_value(entries, "dash_length");
    const auto* gapText = ini_value(entries, "gap_length");
    if (!lines || !text || !dashText || !gapText) return std::nullopt;
    const auto stroke = parse_stroke_style(*lines);
    const auto textStyle = parse_text_style(*text);
    const auto dash = parse_length(*dashText, kDashMin, kDashMax);
    const auto gap = parse_length(*gapText, kGapMin, kGapMax);
    if (!stroke || !textStyle || !dash || !gap) return std::nullopt;
    VisualSettings settings;
    settings.stroke = *stroke;
    settings.text = *textStyle;
    settings.dash = *dash;
    settings.gap = *gap;
    for (std::size_t i = 0; i < kChoiceCount; ++i) {
        const auto* value = ini_value(entries, kChoiceSettings[i].key);
        if (!value) continue;
        const auto choice = parse_choice(kChoiceSettings[i], *value);
        if (!choice) return std::nullopt;
        settings.choices[i] = *choice;
    }
    std::optional<int> preset;
    if (const auto* value = ini_value(entries, "preset")) {
        preset = parse_preset(*value);
        if (!preset) return std::nullopt;
    }
    apply_preset(settings, preset);
    return settings;
}

void reload_visual_settings_if_changed() {
    if (g_modDirectory.empty()) return;
    std::lock_guard<std::mutex> lock(g_visualReloadMutex);
    std::filesystem::file_time_type timestamp{};
    std::uintmax_t bytes = 0;
    if (!current_ini_stamp(timestamp, bytes)) return;
    if (g_visualIniStampValid && timestamp == g_visualIniTimestamp &&
        bytes == g_visualIniBytes) return;

    const auto settings = read_visual_settings();
    if (!settings) {
        write_status("CONFIG_RELOAD: rejected incomplete or invalid INI; keeping active styles.");
        return;
    }
    // Confirm the same complete file is still at this path after parsing.
    std::filesystem::file_time_type verifiedTimestamp{};
    std::uintmax_t verifiedBytes = 0;
    if (!current_ini_stamp(verifiedTimestamp, verifiedBytes) ||
        timestamp != verifiedTimestamp || bytes != verifiedBytes) return;
    const bool changed = use_visual_settings(*settings);
    g_visualIniTimestamp = timestamp;
    g_visualIniBytes = bytes;
    g_visualIniStampValid = true;
    if (changed) {
        write_status(std::string("CONFIG_RELOAD: preset=") + kPresetNames[settings->preset] +
            ", lines=" + line_style_name(settings->stroke) +
            ", dash=" + std::to_string(settings->dash) + ", gap=" + std::to_string(settings->gap) +
            ", label=" + (settings->text == TextStyle::Default ? "default" :
                          settings->text == TextStyle::Inverted ? "inverted" : "box") + describe_choices());
    }
}

// The paint helper receives a pointer into the live UResortMapViewStrokeLayer's
// 72-byte records. Verify the entire relationship instead of treating an
// arbitrary pointer as a stroke record. It also prevents affecting other UI.
bool try_painted_map_record(std::uintptr_t colorPtr, std::int32_t& index) {
    const auto layer = g_mapStrokeLayer.load(std::memory_order_acquire);
    if (!layer || !colorPtr) return false;
    ArrayHeader strokes{};
    if (!read_at(layer + 0x328, strokes) || !strokes.data || strokes.num < 1 ||
        strokes.num > 16384 || strokes.max < strokes.num) return false;
    if (colorPtr < strokes.data + 32) return false;
    const std::uintptr_t offset = colorPtr - strokes.data - 32;
    if (offset % 72 != 0 || offset / 72 >= static_cast<std::size_t>(strokes.num))
        return false;
    return read_at(colorPtr + 24, index); // record +0x38
}

// The game draws closed trails dashed (record +0x3C): it splits the line
// itself and calls the painter once per dash. Since CL9963 at the latest that
// includes trails closed for the season or outside opening hours.
bool painted_record_is_closed(std::uintptr_t colorPtr) {
    std::uint8_t dashed = 0;
    return read_at(colorPtr + 28, dashed) && dashed == 1; // record +0x3C
}

// Space left in a trail's line for its name: rectangles centred on (cx, cy)
// (one for a straight name, a chain of them for a curved one) and aligned to the unit vector (ux, uy), in the same 2-D map coordinates as
// the strokes. Placement, ticking and painting all run on the game thread.
struct NameGap { double cx, cy, ux, uy, halfLength, halfHeight; };
std::unordered_map<std::int32_t, std::vector<NameGap>> g_nameGaps; // by source-record index
bool g_nameGapsShown = false; // false while the game hides the label canvas

bool inside_gap(const NameGap& gap, double x, double y, double margin) {
    const double dx = x - gap.cx, dy = y - gap.cy;
    return std::abs(dx * gap.ux + dy * gap.uy) <= gap.halfLength + margin &&
           std::abs(dy * gap.ux - dx * gap.uy) <= gap.halfHeight + margin;
}

// Split a polyline into the parts outside a name gap.
std::vector<std::vector<Vector2D>> path_outside_gap(const std::vector<Vector2D>& path,
                                                    const NameGap& gap) {
    std::vector<std::vector<Vector2D>> pieces;
    std::vector<Vector2D> piece;
    const auto flush = [&]() {
        if (piece.size() >= 2) pieces.push_back(piece);
        piece.clear();
    };
    for (std::size_t i = 1; i < path.size(); ++i) {
        const Vector2D a = path[i - 1], b = path[i];
        const double dx = a.x - gap.cx, dy = a.y - gap.cy;
        const double start[2] = {dx * gap.ux + dy * gap.uy, dy * gap.ux - dx * gap.uy};
        const double delta[2] = {(b.x - a.x) * gap.ux + (b.y - a.y) * gap.uy,
                                 (b.y - a.y) * gap.ux - (b.x - a.x) * gap.uy};
        const double half[2] = {gap.halfLength, gap.halfHeight};
        double enter = 0.0, leave = 1.0; // part of this segment inside the gap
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
        const auto at = [&](double t) -> Vector2D {
            return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
        };
        const bool crosses = enter < leave;
        if (piece.empty() && (!crosses || enter > 0.0)) piece.push_back(a);
        if (!crosses) {
            piece.push_back(b);
            continue;
        }
        if (enter > 0.0) piece.push_back(at(enter));
        flush();
        if (leave < 1.0) {
            piece.push_back(at(leave));
            piece.push_back(b);
        }
    }
    flush();
    return pieces;
}

// Split a line into the configured dashes and draw each with `paint`. Points
// are 2-D map-local coordinates after native projection, so dash/gap lengths
// do not depend on the stored 3-D path or the camera direction.
template<class Paint>
int paint_dashes(const std::vector<Vector2D>& path, const Paint& paint) {
    double length = 0.0;
    for (std::size_t i = 1; i < path.size(); ++i)
        length += std::hypot(path[i].x - path[i - 1].x, path[i].y - path[i - 1].y);
    if (!std::isfinite(length) || length < 1.0) {
        paint(path);
        return 1;
    }
    // Capture a consistent length pair for this paint call.
    const double configuredDash = g_dashLength.load(std::memory_order_acquire);
    const double configuredGap = g_gapLength.load(std::memory_order_acquire);
    // Bound drawing cost when viewing a very large map at extreme zoom.
    const double scale = std::max(1.0, length /
        (kMaximumDashesPerStroke * (configuredDash + configuredGap)));
    const double dash = configuredDash * scale;
    const double period = (configuredDash + configuredGap) * scale;
    std::vector<Vector2D> segment;
    segment.reserve(path.size() + 2);
    int emitted = 0;
    const auto flush = [&]() {
        if (segment.size() >= 2) {
            paint(segment);
            ++emitted;
        }
        segment.clear();
    };
    double phase = 0.0;
    for (std::size_t i = 1; i < path.size(); ++i) {
        const Vector2D a = path[i - 1], b = path[i];
        const double len = std::hypot(b.x - a.x, b.y - a.y);
        if (len < 1e-8) continue;
        double pos = 0.0;
        while (pos < len - 1e-8) {
            const bool ink = phase < dash - 1e-8;
            const double boundary = ink ? dash : period;
            const double step = std::min(len - pos, boundary - phase);
            if (step <= 1e-8) {
                phase = ink ? dash : 0.0;
                if (ink) flush();
                continue;
            }
            if (ink) {
                const auto lerp = [&](double along) -> Vector2D {
                    const double t = along / len;
                    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
                };
                if (segment.empty()) segment.push_back(lerp(pos));
                segment.push_back(lerp(pos + step));
            }
            pos += step;
            phase += step;
            if (phase >= dash - 1e-8 && phase < period - 1e-8) {
                if (ink) flush();
            }
            if (phase >= period - 1e-8) phase = 0.0;
        }
    }
    flush();
    if (emitted == 0) paint(path);
    return emitted;
}

// What the piste-map options need to know about each source record. Rebuilt
// with the map, and only used on the game thread.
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
void* g_paintSymbolAddress = nullptr;

double path_length(const std::vector<Vector2D>& path) {
    double length = 0.0;
    for (std::size_t i = 1; i < path.size(); ++i)
        length += std::hypot(path[i].x - path[i - 1].x, path[i].y - path[i - 1].y);
    return length;
}

// Call visit(point, unit direction) at `first` and then every `step` along a path.
template<class Visit>
void walk_path(const std::vector<Vector2D>& path, double first, double step, const Visit& visit) {
    double next = first, along = 0.0;
    for (std::size_t i = 1; i < path.size(); ++i) {
        const Vector2D a = path[i - 1], b = path[i];
        const double length = std::hypot(b.x - a.x, b.y - a.y);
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
template<class Paint>
void paint_arrows(const std::vector<Vector2D>& path, bool uphill, float thickness,
                  const Paint& paint) {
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
            paint(std::vector<Vector2D>{{back.x - d.y * size, back.y + d.x * size}, tip,
                                        {back.x + d.y * size, back.y - d.x * size}});
        }
    });
}

// Round dots with a light rim, drawn with the game's own marker painter.
void paint_dots(std::uintptr_t elementList, std::uintptr_t layerId, std::uintptr_t geometry,
                const std::vector<Vector2D>& path, const float* color, float thickness,
                float opacity) {
    constexpr double kMaximumDots = 240.0;
    const double length = path_length(path);
    if (!std::isfinite(length) || length < 1.0) return;
    const float diameter = std::max(4.0f, thickness * 1.15f);
    const double step = std::max(diameter * 2.1, length / kMaximumDots);
    const std::uint8_t circle = 1; // circles do not use the brush
    const std::uintptr_t context[4] = {geometry, reinterpret_cast<std::uintptr_t>(&circle),
                                       elementList, 0};
    const float rim[4] = {g_lightColor[0], g_lightColor[1], g_lightColor[2], opacity * 0.8f};
    const float fill[4] = {color[0], color[1], color[2], color[3] * opacity};
    const auto layer = static_cast<std::int32_t>(layerId);
    walk_path(path, step / 2, step, [&](const Vector2D& p, const Vector2D&) {
        const auto paint = reinterpret_cast<std::uintptr_t>(&context[0]);
        g_originalPaintSymbol(paint, &p, diameter + 3.0f, rim, layer);
        g_originalPaintSymbol(paint, &p, diameter, fill, layer + 1);
    });
}

constexpr float kLampColour[4] = {1.0f, 0.72f, 0.18f, 1.0f}; // night skiing glow

// How to paint a part of a line that is partly behind terrain (see LinesInSight).
struct PartLook { float strength = 1.f; bool edge = false; };
class LinesInSight;
const LinesInSight* g_linesInSight = nullptr; // while a map layer is painted
PartLook part_look(std::uintptr_t colorPtr);

// Every part of a line is drawn through the *original* game painter. Each
// original call owns only its stack TArray view, as in the game's own code.
void __fastcall hooked_paint_line(std::uintptr_t elementList,
                                  std::uintptr_t layerId,
                                  std::uintptr_t geometry,
                                  std::uintptr_t pointArray,
                                  std::uintptr_t colorPtr,
                                  float thickness, float opacity,
                                  unsigned char highlight) {
    if (!g_originalPaintLine) return;
    const PartLook look = part_look(colorPtr);
    opacity *= look.strength;
    const auto original = [&]() {
        g_originalPaintLine(elementList, layerId, geometry, pointArray,
                            colorPtr, thickness, opacity, highlight);
    };
    std::int32_t sourceIndex = -1;
    if (!try_painted_map_record(colorPtr, sourceIndex)) {
        original();
        return;
    }
    const StrokeStyle style = g_strokeStyle;
    const bool bowl = index_is_replaced_bowl(sourceIndex);
    if (bowl && hides_bowl_lines(style)) {
        // Secondary safety net; the generated bowl stroke point arrays are
        // also blanked before they reach the map painter.
        return;
    }
    const std::vector<NameGap>* gap = nullptr;
    if (g_nameGapsShown) {
        const auto found = g_nameGaps.find(sourceIndex);
        if (found != g_nameGaps.end()) gap = &found->second;
    }
    // Closed trails already arrive as the game's own dashes; do not restyle
    // them. Lines of 12 and over are lifts and the bars across line ends.
    const bool plain = !painted_record_is_closed(colorPtr) && thickness < 12.0f;
    const auto* facts = plain ? trail_facts(sourceIndex) : nullptr;
    if (facts && !facts->trail) facts = nullptr;
    const bool dashed = plain && bowl && style == StrokeStyle::Dashed;
    const bool dotted = facts && !bowl && facts->known && !facts->groomed &&
                        g_ungroomedStyle == 1 && g_originalPaintSymbol;
    const bool glow = facts && facts->night && g_nightStyle == 1;
    const bool arrows = facts && !look.edge && g_trailMarkers == kMarkersArrows;
    if (!gap && !dashed && !dotted && !glow && !arrows) {
        original();
        return;
    }

    ArrayHeader points{};
    std::array<float, 4> color{};
    if (!read_at(pointArray, points) || points.num < 2 || points.num > 4096 ||
        points.max < points.num || !points.data || !read_at(colorPtr, color)) {
        original();
        return;
    }
    std::vector<Vector2D> path(static_cast<std::size_t>(points.num));
    if (!safe_copy(path.data(), reinterpret_cast<const void*>(points.data),
                   path.size() * sizeof(Vector2D)) ||
        !std::all_of(path.begin(), path.end(), [](const Vector2D& p) {
            return std::isfinite(p.x) && std::isfinite(p.y) &&
                   std::abs(p.x) <= 1e9 && std::abs(p.y) <= 1e9; })) {
        original();
        return;
    }
    const auto paint_as = [&](const std::vector<Vector2D>& part, std::uintptr_t layer,
                              const float* lineColor, float width, float alpha) {
        ArrayHeader view{reinterpret_cast<std::uintptr_t>(part.data()),
                         static_cast<std::int32_t>(part.size()),
                         static_cast<std::int32_t>(part.size())};
        g_originalPaintLine(elementList, layer, geometry,
            reinterpret_cast<std::uintptr_t>(&view),
            reinterpret_cast<std::uintptr_t>(lineColor), width, alpha, highlight);
    };
    const auto paint = [&](const std::vector<Vector2D>& part) {
        paint_as(part, layerId, color.data(), thickness, opacity);
    };
    std::vector<std::vector<Vector2D>> pieces;
    pieces.push_back(std::move(path));
    if (gap) {
        for (const auto& part : *gap) {
            std::vector<std::vector<Vector2D>> outside;
            for (const auto& piece : pieces)
                for (auto& rest : path_outside_gap(piece, part)) outside.push_back(std::move(rest));
            pieces = std::move(outside);
        }
    }
    int emitted = 0;
    for (const auto& piece : pieces) {
        if (glow) {
            // Two soft bands under the line, like lamplight on the snow.
            paint_as(piece, layerId - 1, kLampColour, thickness + 14.0f, opacity * 0.25f);
            paint_as(piece, layerId - 1, kLampColour, thickness + 8.0f, opacity * 0.45f);
        }
        if (dotted) paint_dots(elementList, layerId, geometry, piece, color.data(), thickness, opacity);
        else if (dashed) emitted += paint_dashes(piece, paint);
        else paint(piece);
        if (arrows)
            paint_arrows(piece, facts->uphill, thickness, [&](const std::vector<Vector2D>& chevron) {
                paint_as(chevron, layerId + 2, color.data(), std::max(2.0f, thickness * 0.5f), opacity);
            });
    }
    if (!dashed) return;
    const auto count = g_dashedStrokes.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count <= 8) {
        write_status("Dashed map stroke " + std::to_string(count) +
                     ": source_index=" + std::to_string(sourceIndex) +
                     ", dash_elements=" + std::to_string(emitted) +
                     ", path_points=" + std::to_string(points.num));
    }
}

// The difficulty symbols along a trail are drawn separately from its line.
// Leave them out if arrows or plain lines were chosen, and where they would
// sit under a trail name.
void __fastcall hooked_paint_symbol(std::uintptr_t context, const Vector2D* position,
                                    float diameter, const float* color, std::int32_t layer) {
    if (g_trailMarkers != kMarkersDefault) return;
    if (g_nameGapsShown && position) {
        // A fixed margin, so a symbol's outer and inner discs go together.
        constexpr double kSymbolMargin = 6.0;
        for (const auto& [index, gap] : g_nameGaps)
            for (const auto& part : gap)
                if (inside_gap(part, position->x, position->y, kSymbolMargin)) return;
    }
    g_originalPaintSymbol(context, position, diameter, color, layer);
}

// Expected UTextBlock and FSlateFontInfo layout for the supported build:
// TextBlock.Font = +0x1E8; Font.OutlineSettings = +0x10;
// OutlineSettings.OutlineColor = +0x10; OutlineSize = +0x00.
// Prefer invoking reflected UMG setters over modifying the live widget.
struct SlateColorParam {
    float r, g, b, a;
    std::uint8_t colorUseRule = 0; // UseColor_Specified
    std::uint8_t pad[3]{};
};
static_assert(sizeof(SlateColorParam) == 20);

// Get the displayed string, without copying FText's opaque engine-owned
// reference-counted representation. FText::ToFString is supplied by UE4SS.
// A bounded copy protects against unexpectedly long/malformed name fields.
std::wstring ftext_to_string(const RC::Unreal::FText* text) {
    if (!text) return {};
    const auto& value = text->ToFString();
    const auto* chars = *value;
    if (!chars) return {};
    std::size_t len = 0;
    while (len < 256 && chars[len] != L'\0') ++len;
    if (len == 0 || len == 256) return {};
    return std::wstring(chars, len);
}

std::wstring ftext_to_label_name(const RC::Unreal::FText* text) {
    std::wstring name = ftext_to_string(text);
    // Normalize case and surrounding whitespace, not punctuation: avoid
    // accidentally matching two different trail names.
    const auto ws = [](wchar_t c) { return std::iswspace(static_cast<wint_t>(c)) != 0; };
    while (!name.empty() && ws(name.front())) name.erase(name.begin());
    while (!name.empty() && ws(name.back())) name.pop_back();
    for (auto& c : name) c = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(c)));
    return name;
}

// The supported geometry record stores its name FText at kSourceRecordNameOffset.
// Collect ALL bowls, independently of the line-visibility configuration.
// We only attempt FText conversion after verifying shape, closed flag, and
// a sane polygon point count. If no names can be read, custom styling is skipped.
void refresh_bowl_names(std::uintptr_t sourceContext) {
    if (!sourceContext) return;
    ArrayHeader source{};
    if (!read_at(sourceContext + 112, source) || !source.data ||
        source.num <= 0 || source.num > kMaxSourceRecords || source.max < source.num)
        return;
    std::unordered_set<std::wstring> collected;
    int bowlCount = 0, unreadable = 0;
    for (int i = 0; i < source.num; ++i) {
        const auto record = source.data + static_cast<std::size_t>(i) * kSourceRecordBytes;
        std::uint8_t shape = 0, closed = 0;
        ArrayHeader points{};
        if (!read_at(record, shape) || !read_at(record + 40, closed) ||
            !read_at(record + 24, points)) continue;
        if (shape != 0 || closed != 1 || points.num < 8 ||
            points.num > kMaxCenterlineBowlPoints || points.max < points.num || !points.data)
            continue;
        ++bowlCount;
        // The game owns this FText for the duration of the synchronous call.
        const auto* nameText = reinterpret_cast<const RC::Unreal::FText*>(record + kSourceRecordNameOffset);
        const auto name = ftext_to_label_name(nameText);
        if (name.empty()) ++unreadable;
        else collected.emplace(name);
    }
    const auto uniqueNameCount = collected.size();
    {
        std::lock_guard<std::mutex> lock(g_bowlNamesMutex);
        g_bowlNames.swap(collected);
    }
    const auto update = g_bowlNamesUpdates.fetch_add(1, std::memory_order_relaxed) + 1;
    if (update <= 4) {
        write_status("Bowl name scan " + std::to_string(update) +
                     ": closed_bowls=" + std::to_string(bowlCount) +
                     ", unique_names=" + std::to_string(uniqueNameCount) +
                     ", unreadable=" + std::to_string(unreadable));
    }
}

// 'default' uses dark text with a light outline; 'inverted' uses light
// text with a dark outline. Only identified bowl TextBlocks are modified.
// Copy a TextBlock's current Font (FSlateFontInfo) into a parameter buffer.
// The buffer is only passed to the reflected SetFont, which copies it properly.
bool copy_text_font(RC::Unreal::UObject* widget, std::vector<std::byte>& font) {
    if (!widget || !g_layout.ready) return false;
    const auto* original = widget->GetValuePtrByPropertyNameInChain<void>(STR("Font"));
    if (!original) return false;
    font.assign(g_layout.fontSize, std::byte{0});
    return safe_copy(font.data(), original, font.size());
}

void set_text_style(RC::Unreal::UObject* widget, std::vector<std::byte>& font,
                    const std::array<float, 4>& fill) {
    SlateColorParam colour{fill[0], fill[1], fill[2], fill[3], 0, {0,0,0}};
    widget->ProcessEvent(g_setFontFn, font.data());
    widget->ProcessEvent(g_setColorFn, &colour);
}

// Dark glyphs with no outline, used inside box plates.
bool apply_plain_dark_text(RC::Unreal::UObject* widget) {
    if (!g_setFontFn || !g_setColorFn) return false;
    std::vector<std::byte> font;
    if (!copy_text_font(widget, font)) return false;
    const std::int32_t noOutline = 0;
    std::memcpy(font.data() + g_layout.fontOutlineSize, &noOutline, sizeof(noOutline));
    set_text_style(widget, font, g_darkColor);
    return true;
}

bool apply_outlined_map_text(std::uintptr_t ptr, bool inverted, std::int32_t leastOutline = 2) {
    if (!ptr || !g_textBlockClass || !g_setFontFn || !g_setColorFn) return false;
    auto* widget = reinterpret_cast<RC::Unreal::UObject*>(ptr);
    if (!widget->IsA(g_textBlockClass)) return false;

    std::vector<std::byte> font;
    if (!copy_text_font(widget, font)) return false;
    std::int32_t outlineSize = 0;
    std::memcpy(&outlineSize, font.data() + g_layout.fontOutlineSize, sizeof(outlineSize));
    if (outlineSize < 0 || outlineSize > 16) return false;
    outlineSize = std::max(outlineSize, leastOutline);
    std::memcpy(font.data() + g_layout.fontOutlineSize, &outlineSize, sizeof(outlineSize));
    const auto& outline = inverted ? g_darkColor : g_lightColor;
    std::memcpy(font.data() + g_layout.fontOutlineColor, outline.data(), sizeof(float) * 4);
    set_text_style(widget, font, inverted ? g_lightColor : g_darkColor);
    return true;
}

// Use the game's own UMG Border layout primitive, as with the resort's
// rectangular location-name plates. The bowl TextBlock becomes a descendant
// of the plate, not a detached sibling. The external CanvasPanelSlot remains
// associated with the whole plate, so map transforms affect them together.
// Dark outer border (1px), light inner plate and dark glyphs.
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

RC::Unreal::UObject* create_plate_widget(RC::Unreal::UClass* klass,
                                          RC::Unreal::UObject* outer) {
    if (!klass || !outer) return nullptr;
    RC::Unreal::FStaticConstructObjectParameters params{klass, outer};
    return RC::Unreal::UObjectGlobals::StaticConstructObject(params);
}

// FSlateBrush offsets confirmed by the game object's reflected layout.
// RoundedBox with zero corner radii renders a filled square rectangle;
// two concentric borders implement a thin dark edge without relying on
// potentially platform-specific SlateBrushOutlineSettings behaviour.
bool set_plate_brush(RC::Unreal::UObject* border, bool black) {
    if (!border || !g_borderSetBrushFn || !g_layout.ready) return false;
    const auto* original = border->GetValuePtrByPropertyNameInChain<void>(STR("Background"));
    if (!original) return false;
    std::vector<std::byte> brush(g_layout.brushSize);
    if (!safe_copy(brush.data(), original, brush.size())) return false;
    brush[g_layout.brushDrawAs] = std::byte{4}; // ESlateBrushDrawType::RoundedBox
    const auto& rgb = black ? g_darkColor : g_lightColor;
    const LinearColorParam tint{rgb[0], rgb[1], rgb[2], rgb[3]};
    std::memcpy(brush.data() + g_layout.brushTintColor, &tint, sizeof(tint));
    brush[g_layout.brushTintRule] = std::byte{0}; // ESlateColorStylingMode::UseColor_Specified
    std::memset(brush.data() + g_layout.brushCornerRadii, 0, g_layout.brushCornerRadiiSize); // square corners
    const float noExtraOutline = 0.f;
    std::memcpy(brush.data() + g_layout.brushOutlineWidth, &noExtraOutline, sizeof(noExtraOutline));
    border->ProcessEvent(g_borderSetBrushFn, brush.data());
    return true;
}

struct BoxResult {
    bool success = false;
    std::string method;
    std::string failure;
};

// Used for both UBorder::SetContent and UContentWidget::SetContent.
bool set_content_checked(RC::Unreal::UObject* host, RC::Unreal::UFunction* fn,
                         RC::Unreal::UObject* content) {
    if (!host || !fn) return false;
    CanvasAddChildParams args{content, nullptr};
    host->ProcessEvent(fn, &args);
    return args.result != nullptr;
}

BoxResult apply_boxed_map_text(RC::Unreal::UObject* textWidget) {
    BoxResult result{};
    if (!textWidget || !g_layout.ready || !g_borderClass || !g_getParentFn ||
        !g_borderSetContentFn || !g_borderSetBrushFn ||
        !g_borderSetPaddingFn || !g_setFontFn || !g_setColorFn ||
        !g_contentWidgetClass || !g_contentSetContentFn) {
        result.failure = "reflection_missing";
        return result;
    }
    const auto labelAddress = reinterpret_cast<std::uintptr_t>(textWidget);
    std::uintptr_t cachedInnerBorder = 0;
    {
        std::lock_guard<std::mutex> lock(g_plateMutex);
        const auto found = g_platedTextBlocks.find(labelAddress);
        if (found != g_platedTextBlocks.end()) cachedInnerBorder = found->second;
    }
    // An existing bowl widget can have its font reset when the map refreshes.
    // Only trust a cached box if its actual parent still matches the exact
    // UBorder we created. This also guards against recycled UObject addresses.
    if (cachedInnerBorder) {
        RC::Unreal::UObject* currentParent = nullptr;
        textWidget->ProcessEvent(g_getParentFn, &currentParent);
        if (reinterpret_cast<std::uintptr_t>(currentParent) == cachedInnerBorder &&
            currentParent->IsA(g_borderClass)) {
            if (!apply_plain_dark_text(textWidget)) {
                result.failure = "cached_font_unavailable";
                return result;
            }
            result.success = true;
            result.method = "already_wrapped";
            return result;
        }
        std::lock_guard<std::mutex> lock(g_plateMutex);
        g_platedTextBlocks.erase(labelAddress);
    }

    std::vector<std::byte> fontCheck;
    if (!copy_text_font(textWidget, fontCheck)) {
        result.failure = "text_font_unavailable";
        return result;
    }

    RC::Unreal::UObject* parent = nullptr;
    textWidget->ProcessEvent(g_getParentFn, &parent);
    if (!parent || parent == textWidget) {
        result.failure = "no_parent";
        return result;
    }

    // Make the inner light-coloured plate first. The
    // label itself will be inserted INSIDE this container.
    auto* inner = create_plate_widget(g_borderClass, parent);
    if (!inner || !set_plate_brush(inner, false)) {
        result.failure = "inner_creation_failed";
        return result;
    }
    MarginParam platePadding{3.f, 1.5f, 3.f, 1.5f};
    inner->ProcessEvent(g_borderSetPaddingFn, &platePadding);

    const bool existingOuter = parent->IsA(g_borderClass);
    RC::Unreal::UObject* outer = existingOuter ? parent :
        create_plate_widget(g_borderClass, parent);
    if (!outer || !set_plate_brush(outer, true)) {
        result.failure = "outer_creation_failed";
        return result;
    }
    MarginParam darkEdge{1.f, 1.f, 1.f, 1.f};
    outer->ProcessEvent(g_borderSetPaddingFn, &darkEdge);

    // The original widget is still parented. Do not reparent it until the
    // new outer border has been placed in its former parent slot.
    if (existingOuter) {
        if (!set_content_checked(outer, g_borderSetContentFn, inner)) {
            result.failure = "existing_border_replace_failed";
            return result;
        }
        if (!set_content_checked(inner, g_borderSetContentFn, textWidget)) {
            set_content_checked(outer, g_borderSetContentFn, textWidget);
            result.failure = "existing_border_text_attach_failed";
            return result;
        }
        result.method = "existing_border";
    } else if (g_canvasPanelClass && parent->IsA(g_canvasPanelClass)) {
        if (!g_canvasSlotClass || !g_canvasAddChildFn || !g_panelRemoveChildFn ||
            !g_canvasSlotSetLayoutFn || !g_canvasSlotSetAutoSizeFn ||
            !g_canvasSlotSetZOrderFn) {
            result.failure = "canvas_api_missing";
            return result;
        }
        std::uintptr_t oldSlot = 0;
        if (!read_at(labelAddress + g_layout.widgetSlot, oldSlot) || !oldSlot ||
            !reinterpret_cast<RC::Unreal::UObject*>(oldSlot)->IsA(g_canvasSlotClass)) {
            result.failure = "label_canvas_slot_missing";
            return result;
        }
        std::vector<std::byte> layout(g_layout.slotLayoutSize);
        std::uint8_t autoSize = 0;
        std::int32_t zOrder = 0;
        if (!safe_copy(layout.data(), reinterpret_cast<void*>(oldSlot + g_layout.slotLayout), layout.size()) ||
            !read_at(oldSlot + g_layout.slotAutoSize, autoSize) ||
            !read_at(oldSlot + g_layout.slotZOrder, zOrder)) {
            result.failure = "canvas_slot_read_failed";
            return result;
        }

        RemoveChildParams remove{textWidget, 0, {}};
        parent->ProcessEvent(g_panelRemoveChildFn, &remove);
        if (!remove.result) {
            result.failure = "canvas_remove_failed";
            return result;
        }
        CanvasAddChildParams add{outer, nullptr};
        parent->ProcessEvent(g_canvasAddChildFn, &add);
        if (!add.result) {
            // Restore the game's original label rather than leave it missing.
            CanvasAddChildParams restore{textWidget, nullptr};
            parent->ProcessEvent(g_canvasAddChildFn, &restore);
            if (restore.result) {
                restore.result->ProcessEvent(g_canvasSlotSetLayoutFn, layout.data());
                restore.result->ProcessEvent(g_canvasSlotSetAutoSizeFn, &autoSize);
                restore.result->ProcessEvent(g_canvasSlotSetZOrderFn, &zOrder);
            }
            result.failure = "canvas_outer_attach_failed";
            return result;
        }
        add.result->ProcessEvent(g_canvasSlotSetLayoutFn, layout.data());
        add.result->ProcessEvent(g_canvasSlotSetAutoSizeFn, &autoSize);
        add.result->ProcessEvent(g_canvasSlotSetZOrderFn, &zOrder);
        if (!set_content_checked(outer, g_borderSetContentFn, inner) ||
            !set_content_checked(inner, g_borderSetContentFn, textWidget)) {
            RemoveChildParams removeOuter{outer, 0, {}};
            parent->ProcessEvent(g_panelRemoveChildFn, &removeOuter);
            CanvasAddChildParams restore{textWidget, nullptr};
            parent->ProcessEvent(g_canvasAddChildFn, &restore);
            if (restore.result) {
                restore.result->ProcessEvent(g_canvasSlotSetLayoutFn, layout.data());
                restore.result->ProcessEvent(g_canvasSlotSetAutoSizeFn, &autoSize);
                restore.result->ProcessEvent(g_canvasSlotSetZOrderFn, &zOrder);
            }
            result.failure = "canvas_contents_attach_failed";
            return result;
        }
        result.method = "canvas_wrapped";
    } else if (parent->IsA(g_contentWidgetClass)) {
        // Most nested labels are inside a SizeBox/Border-like single-child
        // container. Replacing its content preserves that parent's map slot.
        if (!set_content_checked(parent, g_contentSetContentFn, outer)) {
            result.failure = "content_outer_attach_failed";
            return result;
        }
        if (!set_content_checked(outer, g_borderSetContentFn, inner) ||
            !set_content_checked(inner, g_borderSetContentFn, textWidget)) {
            set_content_checked(parent, g_contentSetContentFn, textWidget);
            result.failure = "content_contents_attach_failed";
            return result;
        }
        result.method = "content_wrapped";
    } else {
        // Never wrap a generic multi-child panel (horizontal box, overlay,
        // etc.) unless its slot positioning can be preserved explicitly.
        // Failing closed keeps the original map labels readable.
        result.failure = "parent_not_safe_to_wrap";
        return result;
    }

    // Update the ORIGINAL UTextBlock. The game keeps its UObject pointer,
    // name, font metrics and text properties; only the parent is a UBorder.
    apply_plain_dark_text(textWidget);
    {
        std::lock_guard<std::mutex> lock(g_plateMutex);
        g_platedTextBlocks[labelAddress] = reinterpret_cast<std::uintptr_t>(inner);
    }
    result.success = true;
    return result;
}

// GetChildrenCount and GetChildAt are reflected UPanelWidget methods.
// Traverse ONLY children of the Resort Map's LabelCanvas. A label might be
// nested in a SizeBox/Overlay rather than itself being a UTextBlock.
struct GetPanelChildParams {
    std::int32_t index;
    std::int32_t pad;
    RC::Unreal::UObject* result;
};
static_assert(sizeof(GetPanelChildParams) == 16);

struct LabelPassStats {
    int visited = 0;
    int textBlocks = 0;
    int styled = 0;
    int bowlMatches = 0;
    int noName = 0;
    int panelWidgets = 0;
    int userWidgets = 0;
    int richTextBlocks = 0;
    int boxFailures = 0;
    int boxesNested = 0;
    int boxesDirect = 0;
    int boxesExisting = 0;
    std::vector<RC::Unreal::UObject*> pendingBoxLabels;
};

void restyle_label_widget(RC::Unreal::UObject* widget, int depth,
                          LabelPassStats& stats,
                          const std::unordered_set<std::wstring>& bowlNames,
                          bool nativeIdProven = false) {
    if (!widget || depth > 7 || stats.visited >= 700) return;
    ++stats.visited;
    if (widget->IsA(g_textBlockClass)) {
        ++stats.textBlocks;
        // Name-based mode only: match the displayed text against known bowls.
        // Unrelated label widgets must retain their native appearance.
        auto* text = widget->GetValuePtrByPropertyNameInChain<RC::Unreal::FText>(STR("Text"));
        const auto name = ftext_to_label_name(text);
        if (name.empty()) {
            ++stats.noName;
        } else if (nativeIdProven || bowlNames.find(name) != bowlNames.end()) {
            // nativeIdProven applies only to subtrees rooted at independently
            // verified game-created label widgets, never a whole map canvas.
            ++stats.bowlMatches;
            if (g_textStyle == TextStyle::Default ||
                g_textStyle == TextStyle::Inverted) {
                if (apply_outlined_map_text(reinterpret_cast<std::uintptr_t>(widget),
                                            g_textStyle == TextStyle::Inverted))
                    ++stats.styled;
            } else if (g_textStyle == TextStyle::WhitePlate) {
                // Defer canvas mutations until AFTER child enumeration.
                stats.pendingBoxLabels.push_back(widget);
            }
        }
        return;
    }
    if (g_richTextBlockClass && widget->IsA(g_richTextBlockClass))
        ++stats.richTextBlocks; // RichTextBlock widgets are not handled by TextBlock styling.

    if (g_panelWidgetClass && g_getChildrenCountFn && g_getChildAtFn &&
        widget->IsA(g_panelWidgetClass)) {
        ++stats.panelWidgets;
        std::int32_t numChildren = 0;
        widget->ProcessEvent(g_getChildrenCountFn, &numChildren);
        if (numChildren >= 0 && numChildren <= 600) {
            for (int i = 0; i < numChildren && stats.visited < 700; ++i) {
                GetPanelChildParams child{i, 0, nullptr};
                widget->ProcessEvent(g_getChildAtFn, &child);
                if (child.result && child.result != widget)
                    restyle_label_widget(child.result, depth + 1, stats, bowlNames,
                                         nativeIdProven);
            }
        }
    } else if (g_userWidgetClass && widget->IsA(g_userWidgetClass)) {
        ++stats.userWidgets;
        std::uintptr_t tree = 0;
        std::uintptr_t root = 0;
        if (g_layout.ready &&
            read_at(reinterpret_cast<std::uintptr_t>(widget) + g_layout.userWidgetTree, tree) && tree &&
            read_at(tree + g_layout.widgetTreeRoot, root) && root &&
            root != reinterpret_cast<std::uintptr_t>(widget)) {
            restyle_label_widget(reinterpret_cast<RC::Unreal::UObject*>(root),
                                 depth + 1, stats, bowlNames, nativeIdProven);
        }
    }
}

// Wrap the bowl TextBlocks collected during traversal. Replacing CanvasPanel
// children changes its indexed child list, so this runs after traversal.
void wrap_pending_box_labels(LabelPassStats& stats, bool logFailures, const char* stage) {
    for (auto* label : stats.pendingBoxLabels) {
        const auto outcome = apply_boxed_map_text(label);
        if (outcome.success) {
            ++stats.styled;
            if (outcome.method == "content_wrapped") ++stats.boxesNested;
            else if (outcome.method == "canvas_wrapped") ++stats.boxesDirect;
            else if (outcome.method == "existing_border") ++stats.boxesExisting;
        } else {
            ++stats.boxFailures;
            if (logFailures)
                write_status(std::string(stage) + " box failed: reason=" + outcome.failure);
        }
    }
}

// In name-matching mode, apply text colours before attachment. Box wrapping
// occurs after the game establishes the label's final canvas placement.
bool prime_box_text(RC::Unreal::UObject* textWidget) {
    return apply_plain_dark_text(textWidget);
}

// Native map labels pass through this attachment helper. The callback
// records identity or primes text styling before the canvas receives each label.
// The callback never suppresses or replaces UWidgets: it leaves layout,
// ownership and source-index-associated native placement with the game.
std::uintptr_t g_peakMarkerReturn = 0; // where the game goes on after adding a peak's altitude
void empty_peak_marker(RC::Unreal::UObject* marker);

std::uintptr_t __fastcall hooked_add_map_label(std::uintptr_t panel,
                                                std::uintptr_t child) {
    if (child && !map_left_alone() && g_peakMarkerReturn &&
        reinterpret_cast<std::uintptr_t>(_ReturnAddress()) == g_peakMarkerReturn)
        empty_peak_marker(reinterpret_cast<RC::Unreal::UObject*>(child));
    if (panel && child && g_captureMapAttachments.load(std::memory_order_relaxed) &&
        panel == g_activeLabelCanvas.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> lock(g_mapAttachmentMutex);
        // Only read InternalIndex from the actual, live UWidget
        // supplied by the game. Cap capture in pathological rebuilds.
        std::int32_t internalIndex = -1;
        if (g_mapAttachmentByObjectIndex.size() < 2048 &&
            read_at(child + 0xC, internalIndex) &&
            internalIndex > 0 && internalIndex < 4000000) {
            auto [it, inserted] = g_mapAttachmentByObjectIndex.emplace(
                static_cast<std::uint32_t>(internalIndex), child);
            if (!inserted && it->second != child) it->second = 0; // ambiguous
        }
    }
    if (!g_idLabelStyleEnabled && !map_left_alone() && panel && child && g_originalAddMapLabel &&
        panel == g_activeLabelCanvas.load(std::memory_order_relaxed) &&
        g_textBlockClass && g_setFontFn && g_setColorFn) {
        auto* widget = reinterpret_cast<RC::Unreal::UObject*>(child);
        if (widget->IsA(g_textBlockClass)) {
            auto* text = widget->GetValuePtrByPropertyNameInChain<RC::Unreal::FText>(STR("Text"));
            const auto name = ftext_to_label_name(text);
            bool isBowl = false;
            if (!name.empty()) {
                std::lock_guard<std::mutex> lock(g_bowlNamesMutex);
                isBowl = g_bowlNames.find(name) != g_bowlNames.end();
            }
            if (isBowl) {
                const bool prepared = g_textStyle == TextStyle::WhitePlate
                    ? prime_box_text(widget)
                    : apply_outlined_map_text(child, g_textStyle == TextStyle::Inverted);
                if (prepared) {
                    const auto count = g_preparedLabelCount.fetch_add(1,
                        std::memory_order_relaxed) + 1;
                    if (count <= 8)
                        write_status("Prepared bowl label before canvas attachment: " +
                                     std::to_string(count));
                }
            }
        }
    }
    // Do not reparent or replace the game-owned label widget here.
    return g_originalAddMapLabel(panel, child);
}

// Label placement depends on native stroke point/flag arrays. Hidden-line
// mode must preserve these arrays until after label positioning.
int suppress_hidden_bowl_strokes(
    std::uintptr_t installedStrokeArray,
    const std::array<std::uint64_t, 8>& replacedIndices);

void apply_map_label_style_pass(std::uintptr_t mapWidget, const char* stage);

// Set when the game installs newly projected strokes, so that names along
// trails are moved to match (see hooked_update_map_camera).
bool g_strokesInstalled = false;

// One installed stroke in 2-D map coordinates.
struct StrokePath {
    std::int32_t index = -1;
    std::vector<Vector2D> points;
    std::vector<std::uint8_t> visible; // 0 where the line is behind terrain
    std::array<float, 4> color{};
};

bool read_stroke_path(std::uintptr_t record, StrokePath& path) {
    ArrayHeader points{}, flags{};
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
}

// How strongly to draw each line of a map layer, in the order of the layer's lines.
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
std::uintptr_t g_lineFacingLayer = 0;
void update_line_facing(std::uintptr_t mapWidget);

// Past the limit of the slider a line counts as out of sight.
std::vector<StrokePath> read_stroke_paths(std::uintptr_t layer) {
    std::vector<StrokePath> result;
    ArrayHeader strokes{};
    if (!layer || !read_at(layer + 0x328, strokes) || !strokes.data || strokes.num < 0 ||
        strokes.num > 16384 || strokes.max < strokes.num) return result;
    for (int i = 0; i < strokes.num; ++i) {
        StrokePath path;
        if (!read_stroke_path(strokes.data + static_cast<std::uintptr_t>(i) * 72, path)) continue;
        if (g_farLimit.on && layer == g_lineFacingLayer) {
            if (g_coveredLines != 1) path.visible.assign(path.points.size(), 1);
            if (g_lineFacing.size() == static_cast<std::size_t>(strokes.num)) {
                const auto& line = g_lineFacing[static_cast<std::size_t>(i)];
                if (line.index == path.index && !line.points.empty()) {
                    path.points = line.points;
                    path.visible.assign(line.points.size(), 1);
                    for (std::size_t k = 0; k < line.points.size(); ++k)
                        path.visible[k] = (g_coveredLines != 1 || line.visible[k]) &&
                                          line.steps[k] / kFacingCodes * 2 < kLimitSteps;
                }
            }
        }
        result.push_back(std::move(path));
    }
    return result;
}

// Bowl lines blanked by the hidden, soft shaded and hatched modes. Names along trails still
// follow them.
std::vector<StrokePath> g_hiddenBowlPaths;
std::vector<StrokePath> g_limitedBowlPaths; // the same, out of sight past the slider's limit
const std::vector<StrokePath>& bowl_name_paths() {
    return g_farLimit.on ? g_limitedBowlPaths : g_hiddenBowlPaths;
}

void update_shaded_bowls(std::uintptr_t mapWidget, std::uintptr_t layer,
                         const std::vector<StrokePath>& paths);

// Called by the native map renderer after adding labels to LabelCanvas.
std::uintptr_t __fastcall hooked_install_map_strokes(std::uintptr_t mapWidget,
                                                      std::uintptr_t output) {
    const auto result = g_originalInstallMapStrokes(mapWidget, output);
    if (!mapWidget) return result;
    g_strokesInstalled = true;
    g_hiddenBowlPaths.clear();
    g_lineFacing.clear(); // of the lines before these

    // The installer runs after label creation and transfers its native-owned
    // 72-byte stroke records to StrokeLayer (stroke array at +0x328).
    // Blanking only the installed layer's bowl stroke Num fields prevents
    // its line/circle painter from drawing bowls while preserving the
    // generator output that the label placement algorithm just consumed.
    const StrokeStyle style = g_strokeStyle;
    if (hides_bowl_lines(style)) {
        std::uintptr_t layer = 0;
        int suppressed = -1;
        if (read_at(mapWidget + kMapStrokeLayerOffset, layer) && layer) {
            std::array<std::uint64_t, 8> indices{};
            for (std::size_t i = 0; i < indices.size(); ++i)
                indices[i] = g_bowlIndexBits[i].load(std::memory_order_acquire);
            if (g_trailNamePosition != 0 || shades_bowls(style)) {
                g_hiddenBowlPaths = read_stroke_paths(layer);
                std::erase_if(g_hiddenBowlPaths, [](const StrokePath& path) {
                    return !index_is_replaced_bowl(path.index); });
            }
            suppressed = suppress_hidden_bowl_strokes(layer + 0x328, indices);
            if (shades_bowls(style))
                update_shaded_bowls(mapWidget, layer, g_hiddenBowlPaths);
        }
        const auto call = g_hiddenStrokeCalls.fetch_add(1, std::memory_order_relaxed) + 1;
        if (call <= 12) {
            write_status("Hidden installed stroke layer " + std::to_string(call) +
                         ": suppressed_bowl_strokes=" + std::to_string(suppressed) +
                         ", layer_found=" + std::to_string(layer != 0));
        }
    }

    update_line_facing(mapWidget);
    apply_map_label_style_pass(mapWidget, "stroke-install");
    return result;
}

// Name-based identification mode. ID-based styling runs after full rebuild.
// Rechecking here catches overwritten text; the box cache avoids duplication.
void apply_map_label_style_pass(std::uintptr_t mapWidget, const char* stage) {
    // In ID mode, wait for the native rebuild to finish and produce its
    // geometry-index / UObject-handle associations. Do not guess by name.
    if (g_idLabelStyleEnabled || map_left_alone()) return;
    if (!mapWidget) return;
    std::uintptr_t canvasPtr = 0;
    if (!read_at(mapWidget + kMapLabelCanvasOffset, canvasPtr) || !canvasPtr ||
        !g_panelWidgetClass || !g_getChildrenCountFn || !g_getChildAtFn ||
        !g_textBlockClass) return;

    std::unordered_set<std::wstring> bowlNames;
    {
        std::lock_guard<std::mutex> lock(g_bowlNamesMutex);
        bowlNames = g_bowlNames;
    }
    // Fail closed if no bowl names could be extracted from the current map.
    if (bowlNames.empty()) return;
    LabelPassStats stats{};
    auto* canvas = reinterpret_cast<RC::Unreal::UObject*>(canvasPtr);
    // Only style exact bowl-name matches within the map's dedicated canvas.
    if (g_textStyle == TextStyle::WhitePlate) {
        const auto prevCanvas = g_plateCanvas.exchange(canvasPtr, std::memory_order_relaxed);
        if (prevCanvas != canvasPtr) {
            std::lock_guard<std::mutex> lock(g_plateMutex);
            g_platedTextBlocks.clear();
        }
    }
    restyle_label_widget(canvas, 0, stats, bowlNames);
    wrap_pending_box_labels(stats, g_labelPasses.load(std::memory_order_relaxed) < 3, "Name-match");
    const auto pass = g_labelPasses.fetch_add(1, std::memory_order_relaxed) + 1;
    if (pass <= 8) {
        write_status("Map label pass " + std::to_string(pass) +
                     " (" + stage + "): widgets=" + std::to_string(stats.visited) +
                     ", text_blocks=" + std::to_string(stats.textBlocks) +
                     ", bowl_name_matches=" + std::to_string(stats.bowlMatches) +
                     ", styled=" + std::to_string(stats.styled) +
                     ", box_failures=" + std::to_string(stats.boxFailures) +
                     ", nested_boxes=" + std::to_string(stats.boxesNested) +
                     ", direct_boxes=" + std::to_string(stats.boxesDirect) +
                     ", existing_borders=" + std::to_string(stats.boxesExisting) +
                     ", empty_text=" + std::to_string(stats.noName) +
                     ", panels=" + std::to_string(stats.panelWidgets) +
                     ", user_widgets=" + std::to_string(stats.userWidgets) +
                     ", rich_text_blocks=" + std::to_string(stats.richTextBlocks));
    }
    return;
}

// Collect live widgets using reflected UMG child APIs and valid widget-tree
// roots. Never treat a raw native placement-record handle as a widget pointer.
void collect_canvas_widget_addresses(RC::Unreal::UObject* widget, int depth,
                  std::unordered_set<std::uintptr_t>& addresses,
                  std::unordered_map<std::uint32_t, std::uintptr_t>& objectIndexes) {
    if (!widget || depth > 10 || addresses.size() >= 2048) return;
    const auto widgetAddress = reinterpret_cast<std::uintptr_t>(widget);
    if (!addresses.insert(widgetAddress).second) return;
    // The widget has already been obtained through UMG's reflected API.
    // Never use a native placement handle as a pointer here.
    std::int32_t internalIndex = -1;
    if (read_at(widgetAddress + 0xC, internalIndex) &&
        internalIndex > 0 && internalIndex < 4000000) {
        auto [it, inserted] = objectIndexes.emplace(
            static_cast<std::uint32_t>(internalIndex), widgetAddress);
        if (!inserted && it->second != widgetAddress) it->second = 0;
    }
    if (g_panelWidgetClass && g_getChildrenCountFn && g_getChildAtFn &&
        widget->IsA(g_panelWidgetClass)) {
        std::int32_t n = 0;
        widget->ProcessEvent(g_getChildrenCountFn, &n);
        if (n >= 0 && n <= 600) {
            for (int i = 0; i < n && addresses.size() < 2048; ++i) {
                GetPanelChildParams child{i, 0, nullptr};
                widget->ProcessEvent(g_getChildAtFn, &child);
                if (child.result && child.result != widget)
                    collect_canvas_widget_addresses(child.result, depth + 1, addresses, objectIndexes);
            }
        }
    } else if (g_userWidgetClass && widget->IsA(g_userWidgetClass)) {
        std::uintptr_t tree = 0, root = 0;
        if (g_layout.ready &&
            read_at(reinterpret_cast<std::uintptr_t>(widget) + g_layout.userWidgetTree, tree) && tree &&
            read_at(tree + g_layout.widgetTreeRoot, root) && root &&
            root != reinterpret_cast<std::uintptr_t>(widget)) {
            collect_canvas_widget_addresses(reinterpret_cast<RC::Unreal::UObject*>(root),
                                            depth + 1, addresses, objectIndexes);
        }
    }
}

// Default native-ID styling pass. The only pointers on which we invoke UMG methods
// come from reflected LabelCanvas traversal and from the existing game's
// attachment callback. Native 104-byte records supply only numeric weak
// handles (InternalIndex in word0, reference serial/generation in word1).
// Do not resolve/dereference raw handles or retain object indexes across calls.
void apply_id_label_style_pass(std::uintptr_t mapWidget,
                               std::uintptr_t sourceContext) {
    if (!g_idLabelStyleEnabled || map_left_alone() || !mapWidget || !sourceContext) return;
    const auto pass = g_idLabelStylePasses.fetch_add(1,
        std::memory_order_relaxed) + 1;
    ArrayHeader geometry{}, labelSources{}, placed{};
    const bool labelSourcesOk = read_at(sourceContext + 0x80, labelSources) &&
        labelSources.num >= 0 && labelSources.num <= 1024 &&
        labelSources.max >= labelSources.num &&
        (labelSources.num == 0 || labelSources.data != 0);
    const bool geometryOk = read_at(sourceContext + 0x70, geometry) &&
        geometry.data && geometry.num > 0 && geometry.num <= kMaxSourceRecords &&
        geometry.max >= geometry.num;
    const bool placedOk = read_at(mapWidget + kMapPlacedLabelsOffset, placed) &&
        placed.data && placed.num >= 0 && placed.num <= 1024 &&
        placed.max >= placed.num;
    if (!geometryOk || !labelSourcesOk || !placedOk || !g_textBlockClass ||
        !g_getChildrenCountFn || !g_getChildAtFn || !g_panelWidgetClass) {
        if (pass <= 8) write_status("IDSTYLE skipped: missing geometry, native placement, or UMG reflection");
        return;
    }
    std::uintptr_t canvasAddress = 0;
    if (!read_at(mapWidget + kMapLabelCanvasOffset, canvasAddress) || !canvasAddress) return;
    auto* canvas = reinterpret_cast<RC::Unreal::UObject*>(canvasAddress);
    if (!canvas->IsA(g_panelWidgetClass)) return;

    // Native entries are input metadata ONLY: never interpret +0 as a pointer.
    struct Candidate { int sourceIndex; bool bowl; bool ambiguous; };
    std::unordered_map<std::uint32_t, Candidate> byIndex;
    int unreadable = 0, category1 = 0, bowlCandidates = 0, indexCollisions = 0;
    int unsupportedNativeKeys = 0;
    for (int i = 0; i < placed.num; ++i) {
        std::array<std::byte, 104> record{};
        if (!safe_copy(record.data(),
                reinterpret_cast<const void*>(placed.data +
                    static_cast<std::uintptr_t>(i) * record.size()),
                record.size())) { ++unreadable; continue; }
        std::uint64_t weakHandle = 0, key = 0;
        std::memcpy(&weakHandle, record.data(), sizeof(weakHandle));
        std::memcpy(&key, record.data() + 0x30, sizeof(key));
        const auto category = static_cast<std::uint8_t>(key);
        const int sourceIndex = static_cast<std::int32_t>(key >> 32);
        // Unknown native categories or out-of-range indexes invalidate the
        // placement-layout assumption: never style from a partial table.
        if (!((category == 1 && sourceIndex >= 0 && sourceIndex < geometry.num) ||
              (category == 2 && sourceIndex >= 0 && sourceIndex < labelSources.num))) {
            ++unsupportedNativeKeys;
            continue;
        }
        const bool isBowl = category == 1 && sourceIndex >= 0 &&
            sourceIndex < geometry.num && index_is_replaced_bowl(sourceIndex);
        if (category == 1) ++category1;
        if (isBowl) ++bowlCandidates;
        const auto objectIndex = static_cast<std::uint32_t>(weakHandle);
        const auto serial = static_cast<std::uint32_t>(weakHandle >> 32);
        if (!objectIndex || !serial) continue;
        auto [it, inserted] = byIndex.emplace(objectIndex,
            Candidate{sourceIndex, isBowl, false});
        if (!inserted) { it->second.ambiguous = true; ++indexCollisions; }
    }

    if (unreadable != 0 || unsupportedNativeKeys != 0) {
        if (pass <= 8)
            write_status("LAYOUT native label-placement check failed: unreadable=" +
                std::to_string(unreadable) + ", unsupported_keys=" +
                std::to_string(unsupportedNativeKeys) +
                "; leaving native labels untouched.");
        return;
    }

    // Only style widgets independently identified by reflected UMG traversal
    // and the native attachment callback. Do not interpret packed UObject
    // registry entries as direct widget pointers.
    std::unordered_set<std::uintptr_t> canvasAddresses;
    std::unordered_map<std::uint32_t, std::uintptr_t> liveByIndex;
    collect_canvas_widget_addresses(canvas, 0, canvasAddresses, liveByIndex);
    std::unordered_map<std::uint32_t, std::uintptr_t> attachedByIndex;
    {
        std::lock_guard<std::mutex> lock(g_mapAttachmentMutex);
        attachedByIndex = g_mapAttachmentByObjectIndex;
    }
    std::unordered_set<std::uintptr_t> roots;
    int skippedAmbiguous = 0, absentTree = 0, absentAttachment = 0, mismatch = 0;
    for (const auto& [index, candidate] : byIndex) {
        if (!candidate.bowl) continue;
        if (candidate.ambiguous) { ++skippedAmbiguous; continue; }
        const auto foundTree = liveByIndex.find(index);
        if (foundTree == liveByIndex.end() || !foundTree->second) {
            ++absentTree; continue;
        }
        const auto foundAttachment = attachedByIndex.find(index);
        if (foundAttachment == attachedByIndex.end() || !foundAttachment->second) {
            ++absentAttachment; continue;
        }
        if (foundTree->second != foundAttachment->second ||
            foundTree->second == canvasAddress ||
            !canvasAddresses.count(foundTree->second)) {
            ++mismatch; continue;
        }
        // The two independently obtained live pointers agree.
        // Native weak handles are never dereferenced, and object indexes
        // are not retained after this rebuild.
        roots.insert(foundTree->second);
    }

    // Label roots may be TextBlocks or containers such as SizeBoxes. Style
    // their contained TextBlocks, never unrelated LabelCanvas descendants.
    LabelPassStats stats{};
    const std::unordered_set<std::wstring> unusedNames;
    if (g_textStyle == TextStyle::WhitePlate) {
        const auto previousCanvas = g_plateCanvas.exchange(canvasAddress,
            std::memory_order_relaxed);
        if (previousCanvas != canvasAddress) {
            std::lock_guard<std::mutex> lock(g_plateMutex);
            g_platedTextBlocks.clear();
        }
    }
    for (const auto root : roots) {
        auto* widget = reinterpret_cast<RC::Unreal::UObject*>(root);
        restyle_label_widget(widget, 0, stats, unusedNames, true);
    }
    wrap_pending_box_labels(stats, pass <= 3, "IDSTYLE");
    if (pass <= 8) {
        write_status("IDSTYLE pass=" + std::to_string(pass) +
            " placed=" + std::to_string(placed.num) +
            " category1=" + std::to_string(category1) +
            " bowl_candidates=" + std::to_string(bowlCandidates) +
            " eligible_roots=" + std::to_string(roots.size()) +
            " matched_textblocks=" + std::to_string(stats.bowlMatches) +
            " styled=" + std::to_string(stats.styled) +
            " boxes_nested=" + std::to_string(stats.boxesNested) +
            " boxes_direct=" + std::to_string(stats.boxesDirect) +
            " boxes_existing=" + std::to_string(stats.boxesExisting) +
            " box_failures=" + std::to_string(stats.boxFailures) +
            " skipped_ambiguous=" + std::to_string(skippedAmbiguous) +
            " absent_tree=" + std::to_string(absentTree) +
            " absent_attachment=" + std::to_string(absentAttachment) +
            " mismatched_addresses=" + std::to_string(mismatch) +
            " duplicated_native_indexes=" + std::to_string(indexCollisions) +
            " unreadable=" + std::to_string(unreadable));
    }
}

// --- Trail names along the line -------------------------------------------
// With trail_name_position = along trail, each trail's own label is rotated
// and moved onto a straight part of its line, the line is cut around it (see
// NameGap) and the difficulty dot beside the name is hidden, unless the line
// itself is hidden and the dot is all that shows the difficulty. Trails without
// room for their name keep the game's label. With "curved", a name on a bend is
// shown as separate letters that follow it. Everything here runs on the game
// thread, after the game has created or repositioned its labels.
struct ViewportSizeParams { RC::Unreal::UObject* context; Vector2D result; };
struct ViewportScaleParams { RC::Unreal::UObject* context; float result; };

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
    // Optional: used to keep names off the map's legend panel.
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
std::atomic<unsigned int> g_alongPasses{0};

struct LabelBox { double left, top, right, bottom; };
struct LabelDisc { double x, y, radius; };

// 104-byte native placement record: weak handle +0x00, box +0x08, key +0x30.
// The point on the mountain it belongs to is at +0x38.
struct PlacedLabel {
    std::uint64_t handle; LabelBox box; int category; std::int32_t index; Vector3D anchor;
};
constexpr int kLineLabel = 1, kAreaLabel = 2; // category: trail or lift, area
std::unordered_set<std::uint64_t> g_coveredLabels; // labels hidden behind a mountain

bool read_placed_labels(std::uintptr_t mapWidget, std::vector<PlacedLabel>& result) {
    ArrayHeader placed{};
    if (!read_at(mapWidget + kMapPlacedLabelsOffset, placed) || placed.num < 0 ||
        placed.num > 1024 || placed.max < placed.num || (placed.num > 0 && !placed.data))
        return false;
    for (int i = 0; i < placed.num; ++i) {
        std::array<std::byte, 104> record{};
        if (!read_at(placed.data + static_cast<std::uintptr_t>(i) * record.size(), record))
            return false;
        PlacedLabel label{};
        std::uint64_t key = 0;
        std::memcpy(&label.handle, record.data(), sizeof(label.handle));
        std::memcpy(&label.box, record.data() + 0x08, sizeof(label.box));
        std::memcpy(&key, record.data() + 0x30, sizeof(key));
        std::memcpy(&label.anchor, record.data() + 0x38, sizeof(label.anchor));
        label.category = static_cast<std::uint8_t>(key);
        label.index = static_cast<std::int32_t>(key >> 32);
        result.push_back(label);
    }
    return true;
}

void set_widget_visibility(RC::Unreal::UObject* widget, std::uint8_t visibility) {
    widget->ProcessEvent(g_along.setVisibility, &visibility);
}

void set_dots_hidden(AlongLabel& label, bool hidden) {
    if (label.dotsHidden == hidden) return;
    for (const auto& [dot, original] : label.dots)
        set_widget_visibility(dot, hidden ? kCollapsed : original);
    label.dotsHidden = hidden;
}

bool contains_text(RC::Unreal::UObject* widget, int depth = 0) {
    if (!widget || depth > 6) return false;
    if (widget->IsA(g_textBlockClass)) return true;
    if (!widget->IsA(g_panelWidgetClass)) return false;
    std::int32_t count = 0;
    widget->ProcessEvent(g_getChildrenCountFn, &count);
    for (int i = 0; i < count && i < 16; ++i) {
        GetPanelChildParams child{i, 0, nullptr};
        widget->ProcessEvent(g_getChildAtFn, &child);
        if (contains_text(child.result, depth + 1)) return true;
    }
    return false;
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

std::int32_t child_count(RC::Unreal::UObject* panel);
RC::Unreal::UObject* child_at(RC::Unreal::UObject* panel, std::int32_t index);
// The game draws its labels over the legend, which shows once they are moved.
void keep_legend_on_top(std::uintptr_t mapWidget) {
    RC::Unreal::UObject* legend = nullptr;
    auto* held = reinterpret_cast<RC::Unreal::UObject*>(mapWidget)
        ->GetValuePtrByPropertyNameInChain<RC::Unreal::UObject*>(STR("RootCanvas"));
    auto* root = held ? *held : nullptr;
    if (map_left_alone() || !root || !root->IsA(g_panelWidgetClass) || !g_canvasSlotSetZOrderFn ||
        !read_at(mapWidget + g_along.legendOffset, legend) || !legend) return;
    RC::Unreal::UObject* legendSlot = nullptr;
    std::int32_t own = 0, highest = std::numeric_limits<std::int32_t>::min();
    for (std::int32_t i = 0; i < child_count(root); ++i) {
        auto* child = child_at(root, i);
        RC::Unreal::UObject* slot = nullptr;
        std::int32_t order = 0;
        if (!child || !read_at(reinterpret_cast<std::uintptr_t>(child) + g_layout.widgetSlot, slot) || !slot ||
            !slot->IsA(g_canvasSlotClass) ||
            !read_at(reinterpret_cast<std::uintptr_t>(slot) + g_layout.slotZOrder, order)) continue;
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
        for (std::size_t i = 1; i < curve.size(); ++i) {
            const Vector2D a = curve[i - 1], b = curve[i];
            const double length = std::hypot(b.x - a.x, b.y - a.y);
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
std::vector<LabelDisc> name_discs(const NamePlace& place, const Vector2D& size) {
    const double radius = size.y * 0.45;
    const NameGap& gap = place.whole;
    const double reach = std::max(0.0, size.x / 2 - radius);
    const int steps = std::max(1, static_cast<int>(std::ceil(reach * 2 / (radius * 1.5))));
    std::vector<LabelDisc> result;
    for (int i = 0; i <= steps; ++i) {
        const double along = -reach + reach * 2 * i / steps;
        if (!place.curve.empty()) {
            const Vector2D p = place.at(gap.halfLength + along);
            result.push_back({p.x, p.y, radius});
            continue;
        }
        result.push_back({gap.cx + gap.ux * along, gap.cy + gap.uy * along, radius});
    }
    return result;
}

// Map lines sampled at regular steps, so that a name can avoid junctions and
// other lines running through it.
class LineMap {
public:
    LineMap(const std::vector<StrokePath>& strokes, const std::optional<LabelBox>& area) {
        for (const auto& stroke : strokes) {
            double along = 0.0;
            for (std::size_t i = 1; i < stroke.points.size(); ++i) {
                const Vector2D a = stroke.points[i - 1], b = stroke.points[i];
                const double length = std::hypot(b.x - a.x, b.y - a.y);
                const double start = along;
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
                    m_cells[key(cell(sample.x), cell(sample.y))].push_back(sample);
                }
            }
        }
    }

    // Length of line inside a name's area, leaving out the part of its own
    // trail that the name replaces (from `from` to `to` along that trail).
    double inside(const NameGap& gap, const StrokePath& own, double from, double to) const {
        const double ex = gap.halfLength * std::abs(gap.ux) + gap.halfHeight * std::abs(gap.uy);
        const double ey = gap.halfLength * std::abs(gap.uy) + gap.halfHeight * std::abs(gap.ux);
        int count = 0;
        for (int cy = cell(gap.cy - ey); cy <= cell(gap.cy + ey); ++cy) {
            for (int cx = cell(gap.cx - ex); cx <= cell(gap.cx + ex); ++cx) {
                const auto found = m_cells.find(key(cx, cy));
                if (found == m_cells.end()) continue;
                for (const auto& sample : found->second) {
                    if (sample.stroke == &own && sample.along >= from && sample.along <= to) continue;
                    if (inside_gap(gap, sample.x, sample.y, 0.0)) ++count;
                }
            }
        }
        return count * kStep;
    }

private:
    static constexpr double kStep = 4.0, kCell = 32.0;
    struct Sample { double x, y, along; const StrokePath* stroke; };
    static int cell(double v) {
        return static_cast<int>(std::floor(std::clamp(v, -1e6, 1e6) / kCell));
    }
    static std::uint64_t key(int x, int y) {
        return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) |
               static_cast<std::uint32_t>(y);
    }
    std::unordered_map<std::uint64_t, std::vector<Sample>> m_cells;
};

enum class AlongResult { Placed, TooShort, NoRoom, Crowded };

// What a name has to keep clear of. `lines` supplies the LineMap on demand:
// it is only needed when a new position has to be found.
struct AlongSurroundings {
    std::optional<LabelBox> viewport;
    std::vector<LabelBox> boxes;   // labels that keep the game's position
    std::vector<LabelDisc> discs;  // names already placed along a trail
    std::function<const LineMap&()> lines;
};

// A trail's line as evenly spaced points, smoothed so that letters do not
// wobble over small kinks.
struct SmoothLine {
    std::vector<Vector2D> points;
    std::vector<double> along; // distance along the real line
    std::vector<double> off;   // distance from the real line
    std::vector<unsigned char> visible;
};

SmoothLine smooth_line(const StrokePath& stroke, double length, double reach) {
    const std::size_t count = std::clamp<std::size_t>(static_cast<std::size_t>(length / 3.0), 8, 4000);
    const double step = length / static_cast<double>(count);
    SmoothLine line;
    std::vector<Vector2D> real;
    real.reserve(count + 1);
    std::size_t segment = 1;
    double start = 0.0;
    const auto& path = stroke.points;
    const auto segment_length = [&] {
        return std::hypot(path[segment].x - path[segment - 1].x, path[segment].y - path[segment - 1].y);
    };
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
    for (int pass = 0; pass < 2; ++pass) {
        std::vector<Vector2D> sum(count + 2);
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
        line.off.push_back(std::hypot(line.points[i].x - real[i].x, line.points[i].y - real[i].y));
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
    const auto distances = [](const std::vector<Vector2D>& line) {
        std::vector<double> result(line.size(), 0.0);
        for (std::size_t i = 1; i < line.size(); ++i)
            result[i] = result[i - 1] + std::hypot(line[i].x - line[i - 1].x,
                                                   line[i].y - line[i - 1].y);
        return result;
    };
    std::vector<double> distance = distances(stroke.points);
    double length = distance.back();
    // Leave some line showing at both ends of the name.
    const auto too_short = [&] { return !std::isfinite(length) || length < half * 2 * 1.2; };
    if (too_short()) return AlongResult::TooShort;
    SmoothLine smooth;
    if (curved) {
        smooth = smooth_line(stroke, length, size.y * 0.8);
        distance = distances(smooth.points);
        length = distance.back();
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
            if (first < 0.0) first = distance[i];
            last = distance[i];
        }
        if (last - first > half * 2) {
            middle = (first + last) / 2;
            shown = last - first;
        }
    }

    const auto point_at = [&](double s) -> Vector2D {
        const auto upper = std::upper_bound(distance.begin(), distance.end(), s);
        const std::size_t i = std::clamp<std::size_t>(
            static_cast<std::size_t>(upper - distance.begin()), 1, path.size() - 1);
        const double step = distance[i] - distance[i - 1];
        const double t = step > 1e-9 ? std::clamp((s - distance[i - 1]) / step, 0.0, 1.0) : 0.0;
        return {path[i - 1].x + (path[i].x - path[i - 1].x) * t,
                path[i - 1].y + (path[i].y - path[i - 1].y) * t};
    };
    struct Candidate { double s, score; NamePlace place; };
    // Where a name centred at distance s would go, if the trail is straight
    // enough there. The score (lower is better) leaves out other map lines.
    const auto evaluate_straight = [&](double s) -> std::optional<Candidate> {
        const Vector2D a = point_at(s - half), b = point_at(s + half);
        const double chord = std::hypot(b.x - a.x, b.y - a.y);
        if (chord < half * 2 * 0.9) return std::nullopt;
        double ux = (b.x - a.x) / chord, uy = (b.y - a.y) / chord;
        double low = 0.0, high = 0.0;
        int inside = 0, covered = 0;
        for (std::size_t i = static_cast<std::size_t>(
                 std::lower_bound(distance.begin(), distance.end(), s - half) - distance.begin());
             i < path.size() && distance[i] <= s + half; ++i) {
            const double off = (path[i].y - a.y) * ux - (path[i].x - a.x) * uy;
            low = std::min(low, off);
            high = std::max(high, off);
            ++inside;
            if (!visible[i]) ++covered;
        }
        // Not where the line itself is left out.
        if ((g_coveredLines == 1 || g_farLimit.on) && covered * 4 > inside) return std::nullopt;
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
        std::vector<Vector2D> curve;
        for (int i = 0; i <= steps; ++i) curve.push_back(point_at(s - half + half * 2 * i / steps));
        if (curve.back().x < curve.front().x) std::reverse(curve.begin(), curve.end());
        const Vector2D a = curve.front(), b = curve.back();
        const double chord = std::hypot(b.x - a.x, b.y - a.y);
        if (chord < half) return std::nullopt;
        const double ux = (b.x - a.x) / chord, uy = (b.y - a.y) / chord;
        double sharpest = 0.0, turned = 0.0, steep = 0.0, bow = 0.0, before = 0.0;
        for (std::size_t i = 1; i < curve.size(); ++i) {
            const double dx = curve[i].x - curve[i - 1].x, dy = curve[i].y - curve[i - 1].y;
            const double step = std::hypot(dx, dy);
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
        if (around.viewport) {
            const double r = size.y / 2;
            for (const auto& p : curve)
                if (p.x - r < around.viewport->left || p.x + r > around.viewport->right ||
                    p.y - r < around.viewport->top || p.y + r > around.viewport->bottom)
                    return std::nullopt;
        }
        double off = 0.0;
        int inside = 0, covered = 0;
        for (std::size_t i = static_cast<std::size_t>(
                 std::lower_bound(distance.begin(), distance.end(), s - half) - distance.begin());
             i < path.size() && distance[i] <= s + half; ++i) {
            off = std::max(off, smooth.off[i]);
            ++inside;
            if (!visible[i]) ++covered;
        }
        if (off > size.y * kFurthestOff || ((g_coveredLines == 1 || g_farLimit.on) && covered * 4 > inside))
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
        for (const auto& own : name_discs(g, size)) {
            for (const auto& box : around.boxes) {
                const double dx = std::max({box.left - own.x, 0.0, own.x - box.right});
                const double dy = std::max({box.top - own.y, 0.0, own.y - box.bottom});
                if (dx * dx + dy * dy < own.radius * own.radius) return true;
            }
            for (const auto& disc : around.discs) {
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
        if (const auto c = evaluate(half + (length - half * 2) * i / samples))
            candidates.push_back(*c);
    }
    if (candidates.empty() && !previous) return AlongResult::NoRoom;
    // A line crossing the name at right angles costs about 0.4.
    const LineMap& lines = around.lines();
    const auto add_lines = [&](Candidate& c) {
        double from = c.s - half, to = c.s + half;
        if (curved) { // `lines` uses distances along the real line
            const auto real = [&](double s) {
                const auto found = std::lower_bound(distance.begin(), distance.end(), s);
                return smooth.along[std::min(static_cast<std::size_t>(found - distance.begin()),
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

// The way down from the hub under the mouse: see "Easiest way down".
struct WayDownPart {
    bool bowl = false;
    std::vector<Vector3D> line;
    std::vector<double> along;
    std::vector<std::pair<double, double>> ranges; // the parts of the line to ski
    std::vector<Vector2D> projected;               // the line on the map

    bool covers(const Vector2D& p) const {
        if (bowl || projected.size() != line.size()) return true;
        double best = std::numeric_limits<double>::infinity(), at = 0.0;
        for (std::size_t i = 1; i < projected.size(); ++i) {
            const Vector2D a = projected[i - 1], b = projected[i];
            if (a.x > 1e11 || b.x > 1e11) continue;
            const double dx = b.x - a.x, dy = b.y - a.y, length = dx * dx + dy * dy;
            const double t = length > 1e-9
                ? std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / length, 0.0, 1.0) : 0.0;
            const double off = std::hypot(a.x + dx * t - p.x, a.y + dy * t - p.y);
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
} g_wayDown;
// Which of the ways from a hub is shown. They take turns while the mouse is on it.
struct WayTurn {
    std::int32_t start = -1;
    std::size_t choice = 0;
    std::chrono::steady_clock::time_point since{};
} g_wayTurn;

// The player camera as a simple perspective projection into map units.
struct MapCamera {
    Vector3D origin{}, forward{}, right{}, up{};
    Vector2D centre{}, scale{}; // scale: map units per unit of tangent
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
    constexpr double kRadians = 3.14159265358979323846 / 180.0;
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

// --- Shaded bowls -------------------------------------------------------------
// The shaded styles leave out a bowl's line and fill its area instead. The game
// never projects the outline itself, because the bowl's record holds the
// centreline by then, so it is projected here with the player's camera, like
// the game's own lines.
//
// The game's own area painter (used for terrain parks) is called with a small
// placeholder, and its triangles are exchanged for the bowls' mesh on their way
// to the engine. That allows a different strength at every corner, which fades
// the edges out.
struct BowlRing {
    std::int32_t index = -1;
    std::vector<Vector3D> points;
};
std::vector<BowlRing> g_bowlRings; // outlines of the replaced bowls
// Terrain parks behind mountains. The game paints a park's area flat on the map,
// so it showed through mountains, while the park's own trail line hides properly:
// the game marks which points of every line are behind terrain. The area takes
// those marks from the nearest point of a park trail.
std::unordered_set<std::int32_t> g_parkRecords; // the parks' trail records
struct ParkLine { std::vector<Vector2D> points; std::vector<std::uint8_t> visible; };
std::vector<ParkLine> g_parkLines; // where they are on the map now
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
void* g_paintStrokeLayerAddress = nullptr;

// FSlateDrawElement::MakeCustomVerts, which copies the arrays it is given.
using MakeTrianglesFn = std::uintptr_t(__fastcall*)(std::uintptr_t elementList, std::uintptr_t layerId,
    std::uintptr_t resource, std::uintptr_t vertices, std::uintptr_t indices, std::uintptr_t a6,
    std::uintptr_t a7, std::uintptr_t a8, std::uintptr_t a9, std::uintptr_t a10);
MakeTrianglesFn g_originalMakeTriangles = nullptr;
void* g_makeTrianglesAddress = nullptr;

// The mesh that replaces the triangles of the area being painted right now.
struct PendingMesh {
    const MapArea* area;
    const AreaMesh* mesh;
    std::uintptr_t geometry;
    float strength;
    const std::unordered_set<std::int32_t>* lit; // highlighted trails, if any are
};
thread_local const PendingMesh* t_pendingMesh = nullptr;
std::atomic<unsigned int> g_meshLogs{0};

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
    if (g_meshLogs.fetch_add(1) < 3)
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

// The game's own areas: left out when all of one is behind terrain, and faded
// where its corners are.
void __fastcall hooked_paint_area(std::uintptr_t elementList, std::int32_t layerId,
                                  std::uintptr_t geometry, const MapArea* area, float opacity) {
    const auto original = [&] { g_originalPaintArea(elementList, layerId, geometry, area, opacity); };
    if (t_pendingMesh || !area || (g_coveredLines != 1 && !g_farLimit.on)) return original();
    if (g_parkLines.empty() || area->num < 1 || area->num > 4096) return original();
    std::vector<Vector2D> corners(static_cast<std::size_t>(area->num));
    if (!safe_copy(corners.data(), reinterpret_cast<const void*>(area->points), corners.size() * sizeof(Vector2D)))
        return original();
    constexpr double kFurthest = 400.0; // further from every park trail, it is left alone
    std::vector<float> strength(corners.size(), 1.f);
    std::size_t hidden = 0;
    for (std::size_t i = 0; i < corners.size(); ++i) {
        double best = kFurthest;
        for (const auto& line : g_parkLines)
            for (std::size_t k = 0; k < line.points.size(); ++k) {
                const double d = std::hypot(line.points[k].x - corners[i].x, line.points[k].y - corners[i].y);
                if (d < best) { best = d; strength[i] = line.visible[k] ? 1.f : 0.f; }
            }
        if (strength[i] == 0.f) ++hidden;
    }
    if (hidden == 0) return original();
    // A park mostly behind terrain goes. Otherwise the corners out of sight fade,
    // and its dashed edge, which the painter draws by itself, fades as a whole.
    if (hidden * 2 >= corners.size()) return;
    t_areaStrength = &strength;
    g_originalPaintArea(elementList, layerId, geometry, area,
                        opacity * static_cast<float>(corners.size() - hidden) / static_cast<float>(corners.size()));
    t_areaStrength = nullptr;
}

// Draw a mesh through the game's area painter, with a placeholder for it to fill.
void paint_mesh(std::uintptr_t elementList, std::int32_t layerId, std::uintptr_t geometry,
                const AreaMesh& mesh, const std::array<float, 4>& color, float strength,
                const std::unordered_set<std::int32_t>* lit = nullptr) {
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

std::atomic<unsigned int> g_shadePasses{0};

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
    const auto fixedColour = static_cast<std::size_t>(g_areaColour.load());
    const bool byDifficulty = fixedColour >= kAreaColours.size();
    std::vector<SoftRing> softRings;
    std::vector<std::pair<std::int32_t, Vector2D>> centres;
    if (!g_originalPaintStrokeLayer || !g_paintArea || g_bowlRings.empty()) return;
    const auto camera = map_camera(mapWidget);
    const bool log = g_shadePasses.fetch_add(1) < 6;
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
        // The game's own line has to pass through the area projected here. If
        // it does not, the two projections disagree: do not draw nonsense.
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
std::atomic<unsigned int> g_legendPasses{0};

using BuildLegendFn = void(__fastcall*)(std::uintptr_t mapWidget);
BuildLegendFn g_originalBuildLegend = nullptr;
void* g_buildLegendAddress = nullptr;
using AddLegendRowFn = void(__fastcall*)(std::uintptr_t mapWidget, std::uintptr_t sample,
                                         const RC::Unreal::FText* label, std::uint8_t kind,
                                         std::uint8_t difficulty);
AddLegendRowFn g_addLegendRow = nullptr;
using MakeLegendSampleFn = std::uintptr_t(__fastcall*)(std::uintptr_t mapWidget, void* stroke,
                                                       void* areas);
MakeLegendSampleFn g_makeLegendSample = nullptr;
constexpr std::size_t kLegendRowCountOffset = 0x508, kHoveredLegendRowOffset = 0x510;
constexpr std::size_t kLegendSourceOffset = 0x578; // weak pointer to the trail records
// What the game's legend rows are for: 0 is a difficulty, 1 the lifts.
constexpr std::uint8_t kClosedRow = 2, kTerrainParkRow = 3, kBusyRow = 4, kVeryBusyRow = 5;
std::unordered_map<std::int32_t, LegendSample> g_legendRows; // by position in the game's list

using HighlightLegendFn = void(__fastcall*)(std::uintptr_t mapWidget);
HighlightLegendFn g_originalHighlightLegend = nullptr;
void* g_highlightLegendAddress = nullptr;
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
        // Without the highlight hook the mouse would pick out terrain parks here,
        // so take the row off the game's list, which is only used for that.
        safe_copy(reinterpret_cast<void*>(mapWidget + kLegendRowCountOffset), &before, sizeof(before));
    }
    order_legend_rows(mapWidget, before, own);
    if (g_legendPasses.fetch_add(1) < 4)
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

// The game picks the trails to highlight for the legend row under the mouse. For
// a terrain park row it takes every record with a non-zero number at +0x80. This
// mod's rows are of that kind, and while the game looks through the records
// those numbers say which trails the row stands for. They are put back at once.
void highlight_records(std::uintptr_t mapWidget, const std::function<bool(std::int32_t)>& covers) {
    constexpr std::size_t kParkNumber = 0x80;
    ArrayHeader records{};
    const auto source = g_resolveWeakObject(mapWidget + kLegendSourceOffset);
    std::vector<std::int32_t> saved;
    if (source && read_at(source + 0x70, records) && records.data && records.num > 0 &&
        records.num <= kMaxSourceRecords) {
        for (std::int32_t i = 0; i < records.num; ++i) {
            const auto number = records.data + static_cast<std::uintptr_t>(i) * kSourceRecordBytes + kParkNumber;
            const std::int32_t covered = covers(i) ? 1 : 0;
            std::int32_t before = 0;
            if (!read_at(number, before) ||
                !safe_copy(reinterpret_cast<void*>(number), &covered, sizeof(covered))) break;
            saved.push_back(before);
        }
    }
    g_originalHighlightLegend(mapWidget);
    for (std::size_t i = 0; i < saved.size(); ++i)
        safe_copy(reinterpret_cast<void*>(records.data + i * kSourceRecordBytes + kParkNumber),
                  &saved[i], sizeof(saved[i]));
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
    const std::vector<Vector2D> line{{3.0, kSampleHeight / 2}, {kSampleWidth - 3.0, kSampleHeight / 2}};
    constexpr float kThickness = 4.0f;
    if (kind == LegendSample::Ungroomed) {
        if (g_originalPaintSymbol)
            paint_dots(elementList, static_cast<std::uintptr_t>(layerId + 2), geometry, line,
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
    const auto fixedColour = static_cast<std::size_t>(g_areaColour.load());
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

// The trails the game highlights while the mouse is on a legend row or a name,
// or nothing if all trails are shown normally. The set is an array of 12-byte
// entries, each starting with a source index.
bool g_highlightReadable = false;
std::optional<std::unordered_set<std::int32_t>> highlighted_trails(std::uintptr_t layer) {
    std::uint8_t active = 0;
    ArrayHeader entries{};
    if (!g_highlightReadable || !read_at(layer + 0x3A8, active) || active != 1 ||
        !read_at(layer + 0x358, entries) || !entries.data || entries.num <= 0 ||
        entries.num > kMaxSourceRecords) return std::nullopt;
    std::unordered_set<std::int32_t> trails;
    for (std::int32_t i = 0; i < entries.num; ++i) {
        std::int32_t index = -1;
        if (!read_at(entries.data + static_cast<std::uintptr_t>(i) * 12, index)) return std::nullopt;
        trails.insert(index);
    }
    return trails;
}

// The painter draws the parts of a line behind terrain faintly, but the arrows and
// end bars on them at full strength. While this exists, a map layer holds only the
// parts to show, each as a line of its own. The original lines are not changed.
// Short covered stretches stay faint, so that a small bump does not break a line.
// Longer ones are left out, and the line fades quickly where it goes out of sight.
class LinesInSight {
public:
    explicit LinesInSight(std::uintptr_t layer) {
        const bool way = g_wayDown.active && layer == g_wayDown.layer;
        if ((g_coveredLines != 1 && !way && !g_farLimit.on) || !layer || !read_at(layer + 0x328, m_original) ||
            !m_original.data || m_original.num < 1 || m_original.num > 16384 ||
            m_original.max < m_original.num) return;
        bool changed = false;
        const bool faces = layer == g_lineFacingLayer &&
                           g_lineFacing.size() == static_cast<std::size_t>(m_original.num);
        const auto lit = faces ? highlighted_trails(layer) : std::nullopt;
        for (std::int32_t i = 0; i < m_original.num; ++i) {
            const auto address = m_original.data + static_cast<std::uintptr_t>(i) * sizeof(Record);
            Record record{};
            StrokePath path;
            if (!read_at(address, record)) return;
            const bool readable = read_stroke_path(address, path);
            if (way && readable) {
                const auto part = g_wayDown.parts.find(path.index);
                if (part != g_wayDown.parts.end() && add_way_down(record, path, part->second)) {
                    changed = true;
                    continue;
                }
            }
            if (readable && faces) {
                const auto& facing = g_lineFacing[static_cast<std::size_t>(i)];
                if (facing.index == path.index && !facing.points.empty()) {
                    changed = true;
                    add_facing(record, path, facing, lit && lit->count(path.index));
                    continue;
                }
            }
            if (!readable || g_coveredLines != 1 ||
                std::all_of(path.visible.begin(), path.visible.end(), [](auto v) { return v != 0; })) {
                m_records.push_back(record);
                m_looks.push_back({});
                continue;
            }
            changed = true;
            add_parts(record, path);
        }
        if (!changed) return;
        m_address = layer + 0x328;
        const auto size = static_cast<std::int32_t>(m_records.size());
        const ArrayHeader mine{size ? reinterpret_cast<std::uintptr_t>(m_records.data()) : 0, size, size};
        std::memcpy(reinterpret_cast<void*>(m_address), &mine, sizeof(mine));
        m_outer = g_linesInSight;
        g_linesInSight = this;
    }
    ~LinesInSight() {
        if (!m_address) return;
        g_linesInSight = m_outer;
        std::memcpy(reinterpret_cast<void*>(m_address), &m_original, sizeof(m_original));
    }
    LinesInSight(const LinesInSight&) = delete;
    LinesInSight& operator=(const LinesInSight&) = delete;

    // How to paint the record that a colour belongs to.
    PartLook look(std::uintptr_t colorPtr) const {
        const auto data = reinterpret_cast<std::uintptr_t>(m_records.data());
        if (colorPtr < data + 0x20) return {};
        const auto index = (colorPtr - 0x20 - data) / sizeof(Record);
        return index < m_looks.size() ? m_looks[index] : PartLook{};
    }

private:
    using Record = std::array<std::byte, 72>;

    void add(const Record& record, std::vector<Vector2D> points, std::vector<std::uint8_t> flags,
             PartLook look, bool startBar, bool endBar) {
        if (points.size() < 2) return;
        flags.resize(points.size(), 1); // one per point
        const auto size = static_cast<std::int32_t>(points.size());
        const auto& keptPoints = m_points.emplace_back(std::move(points));
        const auto& keptFlags = m_flags.emplace_back(std::move(flags));
        const ArrayHeader pointView{reinterpret_cast<std::uintptr_t>(keptPoints.data()), size, size};
        const ArrayHeader flagView{reinterpret_cast<std::uintptr_t>(keptFlags.data()), size, size};
        Record part = record;
        std::memcpy(part.data(), &pointView, sizeof(pointView));
        std::memcpy(part.data() + 0x10, &flagView, sizeof(flagView));
        if (!startBar) part[0x34] = std::byte{0};
        if (!endBar) part[0x35] = std::byte{0};
        if (look.edge) // no dashes, arrows or symbols on these few pixels
            for (const std::size_t offset : {0x3C, 0x3D, 0x3E, 0x3F}) part[offset] = std::byte{0};
        m_records.push_back(part);
        look.strength *= m_strength;
        m_looks.push_back(look);
    }

    // The game highlights whole trails. Fade the parts that the way down leaves out.
    // Returns false if it takes in the whole line.
    bool add_way_down(const Record& record, const StrokePath& path, const WayDownPart& part) {
        constexpr float kFaded = 0.25f; // as the game fades other lines
        const std::size_t count = path.points.size();
        std::vector<bool> lit;
        for (std::size_t i = 1; i < count; ++i)
            lit.push_back(part.covers({(path.points[i - 1].x + path.points[i].x) / 2,
                                       (path.points[i - 1].y + path.points[i].y) / 2}));
        if (std::all_of(lit.begin(), lit.end(), [](bool v) { return v; })) return false;
        for (std::size_t from = 0; from < lit.size();) {
            std::size_t to = from;
            while (to < lit.size() && lit[to] == lit[from]) ++to;
            StrokePath piece = path;
            piece.points.assign(path.points.begin() + from, path.points.begin() + to + 1);
            piece.visible.assign(path.visible.begin() + from, path.visible.begin() + to + 1);
            Record own = record;
            if (from > 0) own[0x34] = std::byte{0};
            if (to < lit.size()) own[0x35] = std::byte{0};
            m_strength = lit[from] ? 1.f : kFaded;
            if (g_coveredLines == 1 &&
                std::any_of(piece.visible.begin(), piece.visible.end(), [](auto v) { return v == 0; }))
                add_parts(own, piece);
            else
                add(own, piece.points, {piece.visible.begin(), piece.visible.end()}, {}, true, true);
            from = to;
        }
        m_strength = 1.f;
        return true;
    }

    // Each stretch of the same step is a line of its own. A highlighted trail only
    // fades at the slider's limit.
    void add_facing(const Record& record, const StrokePath& path, const LineFacing& line, bool lit) {
        const auto step = [&](std::size_t i) {
            return lit ? line.steps[i] / kFacingCodes * kFacingCodes : static_cast<int>(line.steps[i]);
        };
        const std::size_t last = line.points.size() - 1;
        for (std::size_t from = 0; from < last;) {
            std::size_t to = from + 1;
            while (to < last && step(to) == step(from)) ++to;
            const int facing = step(from) % kFacingCodes, limit = step(from) / kFacingCodes;
            if (limit < kLimitSteps) {
                StrokePath piece = path;
                piece.points.clear();
                piece.visible.clear();
                for (std::size_t i = from; i <= to; ++i) {
                    if (line.inserted[i] && i != from && i != to) continue;
                    piece.points.push_back(line.points[i]);
                    piece.visible.push_back(line.visible[i]);
                }
                Record own = record;
                if (from > 0) own[0x34] = std::byte{0};
                if (to < last) own[0x35] = std::byte{0};
                m_strength = (1.f - (1.f - kFacingFaintest) * facing / kFacingSteps) *
                             (1.f - static_cast<float>(limit) / kLimitSteps);
                if (g_coveredLines == 1 &&
                    std::any_of(piece.visible.begin(), piece.visible.end(), [](auto v) { return v == 0; }))
                    add_parts(own, piece);
                else
                    add(own, piece.points, {piece.visible.begin(), piece.visible.end()}, {}, true, true);
            }
            from = to;
        }
        m_strength = 1.f;
    }

    void add_parts(const Record& record, const StrokePath& path) {
        constexpr double kShort = 130.0, kLong = 170.0; // covered length: all faint, all hidden
        constexpr double kEdge = 18.0;                  // length of the fade at a ridge
        constexpr int kEdgeSteps = 6;
        const auto& points = path.points;
        const std::size_t count = points.size();
        std::vector<double> along(count, 0.0);
        for (std::size_t i = 1; i < count; ++i)
            along[i] = along[i - 1] + std::hypot(points[i].x - points[i - 1].x,
                                                 points[i].y - points[i - 1].y);
        const auto between = [&](double from, double to) {
            const auto at = [&](double s) -> Vector2D {
                const auto next = std::clamp<std::size_t>(static_cast<std::size_t>(
                    std::upper_bound(along.begin(), along.end(), s) - along.begin()), 1, count - 1);
                const double step = along[next] - along[next - 1];
                const double t = step > 1e-9 ? std::clamp((s - along[next - 1]) / step, 0.0, 1.0) : 0.0;
                return {points[next - 1].x + (points[next].x - points[next - 1].x) * t,
                        points[next - 1].y + (points[next].y - points[next - 1].y) * t};
            };
            std::vector<Vector2D> result{at(from)};
            for (std::size_t i = 0; i < count; ++i)
                if (along[i] > from + 1e-6 && along[i] < to - 1e-6) result.push_back(points[i]);
            result.push_back(at(to));
            return result;
        };
        // Fade from the edge of what is in sight, `direction` along the line.
        const auto fade = [&](double edge, double direction, double room) {
            const double step = std::min(kEdge, room) / kEdgeSteps;
            if (!(step > 0.1)) return;
            for (int k = 0; k < kEdgeSteps; ++k) {
                const double a = edge + direction * step * k, b = a + direction * step;
                add(record, between(std::min(a, b), std::max(a, b)), {},
                    {1.f - (k + 0.5f) / kEdgeSteps, true}, false, false);
            }
        };
        const auto flush = [&](std::size_t first, std::size_t last) { // both included
            add(record, {points.begin() + first, points.begin() + last + 1},
                {path.visible.begin() + first, path.visible.begin() + last + 1}, {},
                first == 0 && path.visible.front(), last + 1 == count && path.visible.back());
        };
        // Nothing in sight: leave out the whole line, however short.
        const auto seen = [](std::uint8_t v) { return v != 0; };
        if (std::none_of(path.visible.begin(), path.visible.end(), seen)) return;
        std::size_t partStart = 0;
        for (std::size_t i = 0; i < count;) {
            if (path.visible[i]) { ++i; continue; }
            std::size_t end = i;
            while (end < count && !path.visible[end]) ++end;
            // From the last point in sight before this stretch to the first after it.
            const bool before = i > 0, after = end < count;
            const std::size_t from = before ? i - 1 : 0, to = after ? end : count - 1;
            const double length = along[to] - along[from];
            if (length > kShort) {
                const float faint = static_cast<float>(std::clamp((kLong - length) / (kLong - kShort), 0.0, 1.0));
                if (before) flush(partStart, from);
                if (faint > 0.f) { // nearly short: between faint and hidden
                    add(record, {points.begin() + from, points.begin() + to + 1},
                        std::vector<std::uint8_t>(to - from + 1, 0), {faint, false}, false, false);
                } else {
                    // No fade from a single point: there is no line to fade.
                    if (before && from > partStart) fade(along[from], 1.0, after ? length / 2 : length);
                    if (after && to + 1 < count && path.visible[to + 1]) fade(along[to], -1.0, before ? length / 2 : length);
                }
                partStart = to;
            }
            i = end;
        }
        // The last part, unless the line ended in a stretch that was cut off.
        if (partStart + 1 < count) flush(partStart, count - 1);
    }

    float m_strength = 1.f; // of the parts being added
    std::uintptr_t m_address = 0;
    const LinesInSight* m_outer = nullptr;
    ArrayHeader m_original{};
    std::vector<Record> m_records;
    std::vector<PartLook> m_looks;
    std::deque<std::vector<Vector2D>> m_points;
    std::deque<std::vector<std::uint8_t>> m_flags;
};

PartLook part_look(std::uintptr_t colorPtr) {
    return g_linesInSight ? g_linesInSight->look(colorPtr) : PartLook{};
}

// The Painted look's sky: pale at the horizon, deepening to blue overhead, as on
// printed piste maps. The game's sky dome has no colours to change, so the sky
// is painted on the map like the bowls, from the top of the view down to the
// skyline of the terrain. Worked out by update_painted_sky.
struct PaintedSky {
    bool on = false;
    std::uintptr_t layer = 0;     // the stroke layer it is painted with
    AreaMesh pale, deep;          // pale everywhere, then deep blue fading in upwards
    std::array<double, 8> key{};  // the view it was made for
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
        if (!g_farLimit.on || !layer || layer != g_lineFacingLayer || g_peaksInstalled < 1 ||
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
// The map's records do not say how a trail is run. Match each one to the game's
// trail register by name and, for repeated names, by where the trail starts.
struct RegisteredTrail { std::int32_t id = -1; Vector3D start{}; bool groomed = false; bool night = false; float length = 0.f; };

std::unordered_map<std::wstring, std::vector<RegisteredTrail>> read_trail_register(
        std::uintptr_t mapWidget) {
    std::unordered_map<std::wstring, std::vector<RegisteredTrail>> result;
    if (!g_world.trailsReady) return result;
    WorldSubsystemParams params{reinterpret_cast<RC::Unreal::UObject*>(mapWidget),
                                g_world.trailMapClass, nullptr};
    g_world.subsystemLibrary->ProcessEvent(g_world.getSubsystem, &params);
    if (!params.result) return result;
    // TMap<int32, FTrailInfo>: sparse array data, then the allocation bits
    // (four inline words, or a heap pointer once there are more).
    const auto map = reinterpret_cast<std::uintptr_t>(params.result) + g_world.trails;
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
        // FTrailInfo starts with its own ID; a mismatch means a changed layout.
        if (!read_at(slot, key) || !read_at(info, id) || key != id ||
            !read_at(info + g_world.curveStart, trail.start) ||
            !read_at(info + g_world.groomed, groomed) || !read_at(info + g_world.night, night) ||
            groomed > 1 || night > 1) return {};
        trail.id = id;
        trail.groomed = groomed != 0;
        trail.night = night != 0;
        if (g_world.length && (!read_at(info + g_world.length, trail.length) ||
                               !std::isfinite(trail.length))) trail.length = 0.f;
        const auto name = ftext_to_label_name(
            reinterpret_cast<const RC::Unreal::FText*>(info + g_world.name));
        if (!name.empty()) result[name].push_back(trail);
    }
    return result;
}

std::atomic<unsigned int> g_factPasses{0};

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
    ArrayHeader source{};
    if (!mapWidget || !sourceContext || !read_at(sourceContext + 0x70, source) || !source.data ||
        source.num < 1 || source.num > kMaxSourceRecords || source.max < source.num) return;
    const auto registered = read_trail_register(mapWidget);
    int trails = 0, matched = 0, ungroomed = 0, night = 0, uphill = 0;
    std::vector<TrailFacts> facts(static_cast<std::size_t>(source.num));
    for (int i = 0; i < source.num; ++i) {
        const auto record = source.data + static_cast<std::uintptr_t>(i) * kSourceRecordBytes;
        auto& fact = facts[static_cast<std::size_t>(i)];
        std::uint8_t shape = 0xFF, closed = 0;
        ArrayHeader points{};
        Vector3D first{}, last{};
        if (!read_at(record, shape) || shape != 0 || !read_at(record + 24, points) ||
            !read_at(record + 40, closed) || points.num < 2 || points.num > 16384 ||
            points.max < points.num || !read_at(points.data, first) ||
            !read_at(points.data + static_cast<std::uintptr_t>(points.num - 1) * sizeof(Vector3D),
                     last)) continue;
        ++trails;
        fact.trail = true;
        fact.uphill = !closed && last.z > first.z; // a bowl's centreline runs downhill
        if (fact.uphill) ++uphill;
        read_at(record + kSourceRecordDifficultyOffset, fact.difficulty);
        std::vector<Vector3D> line(static_cast<std::size_t>(points.num));
        if (safe_copy(line.data(), reinterpret_cast<const void*>(points.data),
                      line.size() * sizeof(Vector3D)))
            fact.length = line_length(closed ? slice_centerline(line) : line);
        const auto name = ftext_to_label_name(
            reinterpret_cast<const RC::Unreal::FText*>(record + kSourceRecordNameOffset));
        const auto found = registered.find(name);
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
        if (!closed && best->length > 0.f) fact.length = best->length;
        ++matched;
        if (!fact.groomed) ++ungroomed;
        if (fact.night) ++night;
    }
    g_trailFacts = std::move(facts);
    if (g_factPasses.fetch_add(1) < 6)
        write_status("TRAILS: registered_names=" + std::to_string(registered.size()) +
                     " on_map=" + std::to_string(trails) + " matched=" + std::to_string(matched) +
                     " ungroomed=" + std::to_string(ungroomed) + " night=" + std::to_string(night) +
                     " stored_uphill=" + std::to_string(uphill));
}

// --- Map information ----------------------------------------------------------
// What a printed piste map says beside its names: when each lift closes, what
// there is at each area, and how much there is to ski at each difficulty. The
// texts are added while the game makes its own labels, so it measures and
// places them together.
using DistanceTextFn = void*(__fastcall*)(void* result, double centimetres);
DistanceTextFn g_distanceText = nullptr; // the game's own, in the player's units
using HourTextFn = void*(__fastcall*)(void* result, float hour);
HourTextFn g_hourText = nullptr;         // the game's own, in the player's clock format
using MakeLiftLabelFn = std::uintptr_t(__fastcall*)(std::uintptr_t mapWidget,
                                                    std::uintptr_t item, bool showSymbol);
MakeLiftLabelFn g_originalMakeLiftLabel = nullptr;
void* g_makeLiftLabelAddress = nullptr;
using MakeAreaLabelFn = std::uintptr_t(__fastcall*)(std::uintptr_t mapWidget, std::uintptr_t area,
                                                    const RC::Unreal::FText* elevation);
MakeAreaLabelFn g_originalMakeAreaLabel = nullptr;
void* g_makeAreaLabelAddress = nullptr;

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
    std::size_t openHour = 0, closeHour = 0, areaId = 0, capabilities = 0, preview = 0;
} g_info;

using Guid = std::array<std::uint64_t, 2>;
std::map<Guid, float> g_liftClosing;             // by the lift's ID
std::map<Guid, std::uint32_t> g_areaCapabilities; // by the area's ID
std::vector<Vector3D> g_buildingPlaces;          // of all buildings with a purpose
bool g_facilitiesKnown = false;                  // an area not in that list has no facilities
std::vector<std::byte> g_symbolFont;             // from the current map's lift labels
int g_liftTimesAdded = 0, g_areasSeen = 0, g_areasMarked = 0, g_signsRemoved = 0, g_peaksHidden = 0;
std::atomic<unsigned int> g_informationPasses{0}, g_totalPasses{0};

// Area records in the map's content: ID, then the corners of a bounding box.
constexpr std::size_t kAreaRecordsOffset = 0x80, kAreaRecordBytes = 0x88;
constexpr std::size_t kAreaBoxOffset = 0x10;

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

// Note when the lifts close and which buildings stand in which area.
void refresh_resort_facts(std::uintptr_t mapWidget, std::uintptr_t sourceContext) {
    g_liftClosing.clear();
    g_areaCapabilities.clear();
    g_buildingPlaces.clear();
    g_symbolFont.clear();
    g_facilitiesKnown = false;
    g_liftTimesAdded = g_areasSeen = g_areasMarked = g_signsRemoved = g_peaksHidden = 0;
    if (!mapWidget || !sourceContext || !(g_info.liftsReady || g_info.buildingsReady)) return;
    WorldSubsystemParams params{reinterpret_cast<RC::Unreal::UObject*>(mapWidget),
                                g_info.registryClass, nullptr};
    g_world.subsystemLibrary->ProcessEvent(g_world.getSubsystem, &params);
    if (!params.result) return;
    const auto registry = reinterpret_cast<std::uintptr_t>(params.result);
    const auto each = [&](std::size_t offset, const auto& use) {
        ArrayHeader list{};
        if (!read_at(registry + offset, list) || !list.data || list.num < 1 || list.num > 16384 ||
            list.max < list.num) return;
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
    ArrayHeader areas{};
    struct Area { Guid id; Vector3D low, high; };
    std::vector<Area> known;
    if (g_info.buildingsReady &&
        (g_areaFacilities == 1 || g_easiestWay == 1 || !map_left_alone()) &&
        read_at(sourceContext + kAreaRecordsOffset, areas) && areas.data &&
        areas.num > 0 && areas.num <= 1024 && areas.max >= areas.num) {
        for (std::int32_t i = 0; i < areas.num; ++i) {
            const auto record = areas.data + static_cast<std::uintptr_t>(i) * kAreaRecordBytes;
            Area area{};
            if (read_at(record, area.id) && read_at(record + kAreaBoxOffset, area.low) &&
                read_at(record + kAreaBoxOffset + sizeof(Vector3D), area.high)) known.push_back(area);
        }
        each(g_info.buildings, [&](std::uintptr_t building) {
            std::uint8_t preview = 0;
            std::uint32_t capabilities = 0;
            Guid id{};
            if (!read_at(building + g_info.preview, preview) || preview ||
                !read_at(building + g_info.capabilities, capabilities) || !capabilities ||
                !read_at(building + g_info.areaId, id)) return;
            ++buildings;
            Vector3D place{};
            reinterpret_cast<RC::Unreal::UObject*>(building)->ProcessEvent(g_info.getLocation, &place);
            g_buildingPlaces.push_back(place);
            for (const auto& area : known) {
                if (area.id != id) continue;
                g_areaCapabilities[id] |= capabilities;
                ++byId;
                return;
            }
            // Not told its area: use the one it stands in, if any.
            constexpr double kMargin = 2000.0; // 20 m
            const Area* nearest = nullptr;
            double best = std::numeric_limits<double>::infinity();
            for (const auto& area : known) {
                if (!(place.x >= area.low.x - kMargin && place.x <= area.high.x + kMargin &&
                      place.y >= area.low.y - kMargin && place.y <= area.high.y + kMargin)) continue;
                const double distance = std::hypot(place.x - (area.low.x + area.high.x) / 2,
                                                   place.y - (area.low.y + area.high.y) / 2);
                if (distance < best) { best = distance; nearest = &area; }
            }
            if (!nearest) return;
            g_areaCapabilities[nearest->id] |= capabilities;
            ++byPlace;
        });
        g_facilitiesKnown = buildings > 0;
    }
    if (g_informationPasses.load() < 6)
        write_status("RESORT: lifts_with_closing_time=" + std::to_string(g_liftClosing.size()) +
                     " buildings=" + std::to_string(buildings) + " areas=" +
                     std::to_string(known.size()) + " placed_by_id=" + std::to_string(byId) +
                     " placed_by_position=" + std::to_string(byPlace));
}

void report_map_information() {
    if (g_informationPasses.fetch_add(1) < 6)
        write_status("INFORMATION: lift_times=" + std::to_string(g_liftTimesAdded) +
                     " areas=" + std::to_string(g_areasSeen) +
                     " areas_with_symbols=" + std::to_string(g_areasMarked) +
                     " signs_removed=" + std::to_string(g_signsRemoved) +
                     " altitude_markers_hidden=" + std::to_string(g_peaksHidden) +
                     " symbol_font=" + (g_symbolFont.empty() ? "missing" : "found"));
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

// The first text in a widget, or the first that is a symbol.
RC::Unreal::UObject* find_text(RC::Unreal::UObject* widget, bool symbol, int depth = 0) {
    if (!widget || depth > 6) return nullptr;
    if (widget->IsA(g_textBlockClass)) {
        if (!symbol) return widget;
        const auto text = ftext_to_label_name(
            widget->GetValuePtrByPropertyNameInChain<RC::Unreal::FText>(STR("Text")));
        return !text.empty() && text.front() >= 0x2300 ? widget : nullptr;
    }
    const auto count = std::min(child_count(widget), 16);
    for (std::int32_t i = 0; i < count; ++i)
        if (auto* found = find_text(child_at(widget, i), symbol, depth + 1)) return found;
    return nullptr;
}

void set_text(RC::Unreal::UObject* widget, const std::wstring& value) {
    const RC::Unreal::FText text(value.c_str());
    alignas(8) std::array<std::byte, RC::Unreal::FText::MaxStorageSize> params{};
    text.CopyBorrowedTo(params.data());
    widget->ProcessEvent(g_info.setText, params.data());
}

// Add a text to a box in the colour of one of the game's own texts. Returns its slot.
RC::Unreal::UObject* add_text(RC::Unreal::UObject* box, RC::Unreal::UObject* like,
                              std::vector<std::byte> font, float height, float opacity,
                              const std::wstring& value) {
    const auto* colour = like->GetValuePtrByPropertyNameInChain<void>(STR("ColorAndOpacity"));
    SlateColorParam tint{};
    if (!colour || font.size() != g_layout.fontSize || !safe_copy(&tint, colour, sizeof(tint)))
        return nullptr;
    tint.a *= opacity;
    std::memcpy(font.data() + g_info.fontHeight, &height, sizeof(height));
    auto* text = create_plate_widget(g_textBlockClass, box);
    if (!text) return nullptr;
    text->ProcessEvent(g_setFontFn, font.data());
    text->ProcessEvent(g_setColorFn, &tint);
    set_text(text, value);
    CanvasAddChildParams params{text, nullptr};
    box->ProcessEvent(g_info.addChild, &params);
    return params.result;
}

float font_height(const std::vector<std::byte>& font) {
    float height = 0.f;
    std::memcpy(&height, font.data() + g_info.fontHeight, sizeof(height));
    return height;
}

constexpr std::uint8_t kAlignCentre = 2, kAlignRight = 3; // EHorizontal/EVerticalAlignment

std::uintptr_t __fastcall hooked_make_lift_label(std::uintptr_t mapWidget, std::uintptr_t item,
                                                 bool showSymbol) {
    const auto result = g_originalMakeLiftLabel(mapWidget, item, showSymbol);
    auto* label = reinterpret_cast<RC::Unreal::UObject*>(result);
    if (!label || !item) return result;
    if (g_symbolFont.empty() && g_areaFacilities == 1)
        if (auto* symbol = find_text(label, true)) copy_text_font(symbol, g_symbolFont);
    Guid id{};
    if (g_liftTimes != 1 || !showSymbol || !g_hourText || !read_at(item + 8, id)) return result;
    const auto closing = g_liftClosing.find(id);
    if (closing == g_liftClosing.end()) return result;
    // The plate holds one row: the lift's symbol, then its name. Zoomed
    // out, the game leaves out the symbol; leave out the time as well.
    auto* row = child_at(label, 0);
    auto* name = find_text(child_at(row, child_count(row) - 1), false);
    std::vector<std::byte> font;
    if (!name || !copy_text_font(name, font)) return result;
    RC::Unreal::FText hour;
    g_hourText(&hour, closing->second);
    const float height = font_height(font) * 0.9f;
    auto* slot = add_text(row, name, std::move(font), height, 1.f, L"\u00B7 " + hour.ToString());
    if (!slot) return result;
    std::uint8_t centre = kAlignCentre;
    MarginParam margin{4.f, 0.f, 0.f, 0.f};
    slot->ProcessEvent(g_info.centreInRow, &centre);
    slot->ProcessEvent(g_info.padInRow, &margin);
    ++g_liftTimesAdded;
    return result;
}

// The altitude on a peak. The game still places it among the other labels, so
// leave it without any size to keep it from pushing names aside.
void empty_peak_marker(RC::Unreal::UObject* marker) {
    if (!g_borderClass || !g_borderSetPaddingFn || !g_along.setVisibility ||
        !marker->IsA(g_borderClass)) return;
    if (auto* text = child_at(marker, 0)) set_widget_visibility(text, kCollapsed);
    MarginParam none{};
    marker->ProcessEvent(g_borderSetPaddingFn, &none);
    set_widget_visibility(marker, kCollapsed);
    ++g_peaksHidden;
}

// Without a sign the small texts need more weight: all but the name become larger.
void outline_hub_texts(RC::Unreal::UObject* widget, const RC::Unreal::UObject* name, int depth = 0) {
    constexpr float kLarger = 1.15f;
    constexpr std::int32_t kOutline = 3;
    if (!widget || depth > 6) return;
    if (widget->IsA(g_textBlockClass)) {
        std::vector<std::byte> font;
        if (widget != name && copy_text_font(widget, font)) {
            const float height = font_height(font) * kLarger;
            std::memcpy(font.data() + g_info.fontHeight, &height, sizeof(height));
            widget->ProcessEvent(g_setFontFn, font.data());
        }
        apply_outlined_map_text(reinterpret_cast<std::uintptr_t>(widget), false, kOutline);
        return;
    }
    const auto count = std::min(child_count(widget), 16);
    for (std::int32_t i = 0; i < count; ++i) outline_hub_texts(child_at(widget, i), name, depth + 1);
}

// Takes the sign from behind a hub's texts, which become dark with a light edge.
void remove_hub_sign(RC::Unreal::UObject* label) {
    if (!g_borderClass || !g_borderSetBrushFn || !g_layout.ready || !label->IsA(g_borderClass)) return;
    const auto* original = label->GetValuePtrByPropertyNameInChain<void>(STR("Background"));
    std::vector<std::byte> brush(g_layout.brushSize);
    if (!original || !safe_copy(brush.data(), original, brush.size())) return;
    brush[g_layout.brushDrawAs] = std::byte{0}; // ESlateBrushDrawType::NoDrawType
    label->ProcessEvent(g_borderSetBrushFn, brush.data());
    outline_hub_texts(label, find_text(label, false)); // the name comes first
    ++g_signsRemoved;
}

void colour_texts(RC::Unreal::UObject* widget, const std::array<float, 4>& fill,
                  const std::array<float, 4>* edge, int& changed, int depth = 0);

// The sign in the dark colour with light texts, so that it goes with the lift names.
void darken_hub_sign(RC::Unreal::UObject* label) {
    if (!g_borderClass || !g_borderSetBrushFn || !g_layout.ready || !label->IsA(g_borderClass)) return;
    const auto* original = label->GetValuePtrByPropertyNameInChain<void>(STR("Background"));
    std::vector<std::byte> brush(g_layout.brushSize);
    if (!original || !safe_copy(brush.data(), original, brush.size())) return;
    std::memcpy(brush.data() + g_layout.brushTintColor, g_darkColor.data(), sizeof(float) * 4);
    brush[g_layout.brushTintRule] = std::byte{0}; // ESlateColorStylingMode::UseColor_Specified
    label->ProcessEvent(g_borderSetBrushFn, brush.data());
    int changed = 0;
    colour_texts(label, g_lightColor, nullptr, changed);
}

void add_facility_symbols(RC::Unreal::UObject* label, const Guid& id, bool onSign);

std::uintptr_t __fastcall hooked_make_area_label(std::uintptr_t mapWidget, std::uintptr_t area,
                                                 const RC::Unreal::FText* elevation) {
    const auto result = g_originalMakeAreaLabel(mapWidget, area, elevation);
    auto* label = reinterpret_cast<RC::Unreal::UObject*>(result);
    ++g_areasSeen;
    Guid id{};
    if (!label || !area || !read_at(area, id)) return result;
    const auto found = g_areaCapabilities.find(id);
    const bool onSign = map_left_alone() || !g_facilitiesKnown ||
        (found != g_areaCapabilities.end() && (found->second & kTicketOffice));
    if (g_areaFacilities == 1 && !g_symbolFont.empty()) add_facility_symbols(label, id, onSign);
    if (!onSign) remove_hub_sign(label);
    else if (!map_left_alone()) darken_hub_sign(label);
    return result;
}

void add_facility_symbols(RC::Unreal::UObject* label, const Guid& id, bool onSign) {
    const auto capabilities = g_areaCapabilities.find(id);
    if (capabilities == g_areaCapabilities.end()) return;
    std::vector<const wchar_t*> symbols;
    for (const auto& facility : kFacilitySymbols)
        if (capabilities->second & facility.capability) symbols.push_back(facility.symbol);
    auto* column = child_at(label, 0); // the name, then the altitude
    auto* name = child_at(column, 0);
    auto* altitude = child_count(column) == 2 ? child_at(column, 1) : nullptr;
    auto* nameText = find_text(name, false);
    if (symbols.empty() || !nameText) return;

    // One row if it fits, otherwise two of about the same width. Widgets have no
    // size yet at this point, so count in symbols: the altitude is as wide as three.
    constexpr float kHeight = 13.f;
    const float spacing = onSign ? 4.f : 6.f; // room for the light edges
    constexpr std::size_t kWidest = 7;
    const std::size_t lead = altitude ? 3 : 0;
    const std::size_t firstRow = symbols.size() + lead <= kWidest
        ? symbols.size()
        : std::max<std::size_t>(2, (symbols.size() + 1 - lead) / 2);
    const auto add_row = [&]() -> RC::Unreal::UObject* {
        auto* row = create_plate_widget(g_info.rowClass, column);
        CanvasAddChildParams params{row, nullptr};
        if (row) column->ProcessEvent(g_info.addChild, &params);
        std::uint8_t centre = kAlignCentre;
        if (params.result) params.result->ProcessEvent(g_info.centreInColumn, &centre);
        return params.result ? row : nullptr;
    };
    const auto place = [](RC::Unreal::UObject* slot, float left) {
        if (!slot) return;
        std::uint8_t centre = kAlignCentre;
        MarginParam margin{left, 0.f, 0.f, 0.f};
        slot->ProcessEvent(g_info.centreInRow, &centre);
        slot->ProcessEvent(g_info.padInRow, &margin);
    };
    auto* row = add_row();
    if (!row) return;
    if (altitude) {
        // "2,100 m - " and then the symbols; no dash without a sign. Adding a widget
        // to a box takes it out of the one it was in.
        auto* altitudeText = find_text(altitude, false);
        std::vector<std::byte> font;
        CanvasAddChildParams move{altitude, nullptr};
        row->ProcessEvent(g_info.addChild, &move);
        place(move.result, 0.f);
        if (onSign && altitudeText && copy_text_font(altitudeText, font)) {
            const float height = font_height(font);
            place(add_text(row, altitudeText, std::move(font), height, 1.f, L"-"), spacing);
        }
    }
    for (std::size_t i = 0; i < symbols.size(); ++i) {
        if (i == firstRow && !(row = add_row())) break;
        const float left = child_count(row) ? spacing : 0.f;
        place(add_text(row, nameText, g_symbolFont, kHeight, 1.f, symbols[i]), left);
    }
    ++g_areasMarked;
}

// The game's legend has a row for each difficulty: a symbol and its name. Put
// the number and total length of its runs at the right-hand end.
void update_legend_totals(std::uintptr_t mapWidget) {
    struct SlotSize { float value; std::uint8_t rule; std::uint8_t pad[3]; };
    constexpr std::uint8_t kDifficultyRow = 0;
    ArrayHeader rows{};
    RC::Unreal::UObject* list = nullptr;
    if (map_left_alone() || !g_info.textReady || !g_info.legendRows || !g_distanceText || !mapWidget ||
        !read_at(mapWidget + kLegendRowCountOffset - 8, rows) || !rows.data || rows.num < 1 ||
        rows.num > 64 || rows.max < rows.num || !read_at(mapWidget + g_info.legendRows, list) ||
        !list || child_count(list) < rows.num) return;
    std::array<int, 4> runs{};
    std::array<double, 4> lengths{};
    for (const auto& fact : g_trailFacts) {
        if (!fact.trail || fact.difficulty >= runs.size()) continue;
        ++runs[fact.difficulty];
        lengths[fact.difficulty] += fact.length;
    }
    int written = 0;
    for (std::int32_t i = 0; i < rows.num; ++i) {
        // 12-byte records: weak pointer to the row, kind, difficulty.
        const auto record = rows.data + static_cast<std::uintptr_t>(i) * 12;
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
        SlotSize fill{1.f, 1, {}}; // take the rest of the row
        std::uint8_t centre = kAlignCentre, right = kAlignRight;
        MarginParam margin{14.f, 0.f, 0.f, 0.f};
        slot->ProcessEvent(g_info.sizeInRow, &fill);
        slot->ProcessEvent(g_info.alignInRow, &right);
        slot->ProcessEvent(g_info.centreInRow, &centre);
        slot->ProcessEvent(g_info.padInRow, &margin);
        ++written;
    }
    if (g_totalPasses.fetch_add(1) < 8) {
        double total = 0.0;
        for (const double length : lengths) total += length;
        write_status("TOTALS: rows=" + std::to_string(written) + " runs=" +
                     std::to_string(runs[0]) + "/" + std::to_string(runs[1]) + "/" +
                     std::to_string(runs[2]) + "/" + std::to_string(runs[3]) +
                     " metres=" + std::to_string(static_cast<long long>(total / 100.0)));
    }
}

// The game's own total above the rows counts bowls differently. Show the sum of
// the rows instead, so that the legend agrees with itself. The line is found by
// the game's number in it; with imperial units it gives an area and is left alone.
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
    const auto count = child_count(list);
    bool found = false, done = false;
    for (std::int32_t i = 0; !old.empty() && !found && i < count; ++i) {
        auto* text = find_text(child_at(list, i), false);
        const auto* value = text
            ? text->GetValuePtrByPropertyNameInChain<RC::Unreal::FText>(STR("Text")) : nullptr;
        if (!value) continue;
        std::wstring line = value->ToString();
        const auto at = line.find(old);
        done = done || line.find(replacement) != std::wstring::npos;
        if (at == std::wstring::npos) continue;
        found = true;
        if (old != replacement) set_text(text, line.replace(at, old.size(), replacement));
    }
    if (g_informationPasses.load() < 8)
        write_status("LENGTH: game_metres=" + std::to_string(static_cast<long long>(gameTotal / 100.0)) +
                     " shown_metres=" + std::to_string(static_cast<long long>(total / 100.0)) +
                     " line=" + (found ? "replaced" : done ? "already replaced" : "not found"));
}

std::size_t parameter_bytes(RC::Unreal::UFunction* fn);

void resolve_information_functions() {
    using RC::Unreal::UObjectGlobals::StaticFindObject;
    const auto find = [](RC::Unreal::UFunction*& target, const wchar_t* path, std::size_t bytes) {
        target = StaticFindObject<RC::Unreal::UFunction*>(nullptr, nullptr, path);
        return target && parameter_bytes(target) == bytes;
    };
    const auto field = [](const wchar_t* owner, const wchar_t* name, std::size_t size,
                          std::size_t& offset) {
        auto* type = StaticFindObject<RC::Unreal::UStruct*>(nullptr, nullptr, owner);
        auto* property = type ? type->GetPropertyByNameInChain(name) : nullptr;
        if (!property || static_cast<std::size_t>(property->GetSize()) != size) return false;
        offset = static_cast<std::size_t>(property->GetOffset_Internal());
        return true;
    };
    if (!find(g_info.setOpacity, L"/Script/UMG.Widget:SetRenderOpacity", sizeof(float)))
        g_info.setOpacity = nullptr;
    if (!find(g_info.setScale, L"/Script/UMG.Widget:SetRenderScale", sizeof(Vector2D)))
        g_info.setScale = nullptr;
    g_info.textReady = g_layout.ready &&
        find(g_info.setText, L"/Script/UMG.TextBlock:SetText", 0x10) &&
        find(g_info.addChild, L"/Script/UMG.PanelWidget:AddChild", sizeof(CanvasAddChildParams)) &&
        find(g_info.centreInColumn, L"/Script/UMG.VerticalBoxSlot:SetHorizontalAlignment", 1) &&
        find(g_info.centreInRow, L"/Script/UMG.HorizontalBoxSlot:SetVerticalAlignment", 1) &&
        find(g_info.alignInRow, L"/Script/UMG.HorizontalBoxSlot:SetHorizontalAlignment", 1) &&
        find(g_info.padInRow, L"/Script/UMG.HorizontalBoxSlot:SetPadding", sizeof(MarginParam)) &&
        find(g_info.sizeInRow, L"/Script/UMG.HorizontalBoxSlot:SetSize", 8) &&
        field(L"/Script/SlateCore.SlateFontInfo", L"Size", sizeof(float), g_info.fontHeight) &&
        g_info.fontHeight + sizeof(float) <= g_layout.fontSize;
    if (!field(L"/Script/SkiResortSimulator.ResortMapViewWidget", L"LegendRows", 8, g_info.legendRows))
        g_info.legendRows = 0;
    if (!field(L"/Script/SkiResortSimulator.ResortMapViewWidget", L"LegendStats", 8, g_info.legendStats))
        g_info.legendStats = 0;
    g_info.rowClass = StaticFindObject<RC::Unreal::UClass*>(nullptr, nullptr,
                                                           L"/Script/UMG.HorizontalBox");
    g_info.columnClass = StaticFindObject<RC::Unreal::UClass*>(nullptr, nullptr,
                                                              L"/Script/UMG.VerticalBox");
    if (!g_info.rowClass || !g_info.columnClass) g_info.textReady = false;
    constexpr const wchar_t* kRegistry = L"/Script/SkiResortSimulator.PlaceableRegistrySubsystem";
    constexpr const wchar_t* kLift = L"/Script/SkiResortSimulator.LiftActor";
    constexpr const wchar_t* kBuilding = L"/Script/SkiResortSimulator.BuildingActor";
    g_info.registryClass = StaticFindObject<RC::Unreal::UClass*>(nullptr, nullptr, kRegistry);
    const bool registry = g_info.registryClass && g_world.subsystemLibrary && g_world.getSubsystem &&
        parameter_bytes(g_world.getSubsystem) == sizeof(WorldSubsystemParams);
    g_info.liftsReady = registry &&
        field(kRegistry, L"Lifts", sizeof(ArrayHeader), g_info.lifts) &&
        field(kLift, L"OpenHour", sizeof(float), g_info.openHour) &&
        field(kLift, L"CloseHour", sizeof(float), g_info.closeHour) &&
        find(g_info.getPlaceableId, L"/Script/SkiResortSimulator.PlaceableActor:GetPlaceableId",
             sizeof(Guid));
    g_info.buildingsReady = registry && g_info.rowClass &&
        field(kRegistry, L"Buildings", sizeof(ArrayHeader), g_info.buildings) &&
        field(kBuilding, L"EffectiveCapabilities", sizeof(std::uint32_t), g_info.capabilities) &&
        field(kBuilding, L"HubId", sizeof(Guid), g_info.areaId) &&
        field(kBuilding, L"bIsPreview", 1, g_info.preview) &&
        find(g_info.getLocation, L"/Script/Engine.Actor:K2_GetActorLocation", sizeof(Vector3D));
}

// Placement records hold weak handles. Match their object index to the label
// canvas's own children instead of resolving the handle.
std::unordered_map<std::uint32_t, RC::Unreal::UObject*> canvas_children(RC::Unreal::UObject* canvas) {
    std::unordered_map<std::uint32_t, RC::Unreal::UObject*> result;
    std::int32_t count = 0;
    canvas->ProcessEvent(g_getChildrenCountFn, &count);
    for (int i = 0; i < count && i < 2048; ++i) {
        GetPanelChildParams child{i, 0, nullptr};
        canvas->ProcessEvent(g_getChildAtFn, &child);
        std::int32_t objectIndex = -1;
        if (child.result &&
            read_at(reinterpret_cast<std::uintptr_t>(child.result) + 0xC, objectIndex))
            result[static_cast<std::uint32_t>(objectIndex)] = child.result;
    }
    return result;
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
    struct Hub { Guid id{}; Vector3D low{}, high{}; std::string name; std::wstring shownName; };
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
    constexpr double kHubMargin = 2000.0; // 20 m around a hub's box
    constexpr double kLooseEnd = 4000.0;  // a trail's end this close to another trail joins it
    TrailNetwork network;
    ArrayHeader items{}, areas{}, nodes{};
    if (!read_at(sourceContext + 0x70, items) || !items.data || items.num < 1 ||
        items.num > kMaxSourceRecords || items.max < items.num ||
        !read_at(sourceContext + kAreaRecordsOffset, areas) || !areas.data || areas.num < 1 ||
        areas.num > 1024 || areas.max < areas.num) return;
    WorldSubsystemParams params{reinterpret_cast<RC::Unreal::UObject*>(mapWidget),
                                g_world.trailMapClass, nullptr};
    g_world.subsystemLibrary->ProcessEvent(g_world.getSubsystem, &params);
    if (!params.result ||
        !read_at(reinterpret_cast<std::uintptr_t>(params.result) + g_world.junctions, nodes) ||
        nodes.num < 0 || nodes.num > 16384 || nodes.max < nodes.num || (nodes.num && !nodes.data)) return;

    const auto narrow = [](const std::wstring& text) {
        std::string result;
        for (const wchar_t c : text) result.push_back(c < 128 ? static_cast<char>(c) : '?');
        return result;
    };
    for (std::int32_t i = 0; i < areas.num; ++i) {
        const auto record = areas.data + static_cast<std::uintptr_t>(i) * kAreaRecordBytes;
        TrailNetwork::Hub hub;
        if (!read_at(record, hub.id) || !read_at(record + kAreaBoxOffset, hub.low) ||
            !read_at(record + kAreaBoxOffset + sizeof(Vector3D), hub.high)) return;
        hub.name = narrow(ftext_to_label_name(reinterpret_cast<const RC::Unreal::FText*>(record + 0x78)));
        hub.shownName = ftext_to_string(reinterpret_cast<const RC::Unreal::FText*>(record + 0x78));
        network.hubs.push_back(std::move(hub));
    }
    const auto inside = [&](const TrailNetwork::Hub& hub, const Vector3D& p) {
        return p.x >= hub.low.x - kHubMargin && p.x <= hub.high.x + kHubMargin &&
               p.y >= hub.low.y - kHubMargin && p.y <= hub.high.y + kHubMargin;
    };

    std::unordered_map<std::int32_t, int> byId; // the game's trail ID
    for (std::int32_t i = 0; i < items.num; ++i) {
        const auto* facts = trail_facts(i);
        if (!facts || !facts->trail) continue;
        const auto record = items.data + static_cast<std::uintptr_t>(i) * kSourceRecordBytes;
        ArrayHeader points{};
        std::uint8_t ringed = 0, closed = 0;
        if (!read_at(record + 24, points) || !read_at(record + 40, ringed) ||
            !read_at(record + 0x73, closed) || !points.data || points.num < 2 || points.num > 16384) continue;
        std::vector<Vector3D> line(static_cast<std::size_t>(points.num));
        if (!safe_copy(line.data(), reinterpret_cast<const void*>(points.data),
                       line.size() * sizeof(Vector3D))) continue;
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
                if (inside(network.hubs[h], trail.line[k])) touch(trail.along[k]);
            for (const auto& p : ring)
                if (inside(network.hubs[h], p)) touch(nearest_on_trail(trail, p).first);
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
    int bases = 0, closed = 0;
    for (const auto& hub : network.hubs) {
        const auto found = g_areaCapabilities.find(hub.id);
        if (found != g_areaCapabilities.end() && (found->second & kTicketOffice)) ++bases;
    }
    for (const auto& trail : network.trails) if (trail.closed) ++closed;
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
    const auto is_base = [&](std::size_t hub) {
        const auto found = g_areaCapabilities.find(network.hubs[hub].id);
        return found != g_areaCapabilities.end() && (found->second & kTicketOffice);
    };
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
        WayEnd end{network.hubs[to].shownName};
        end.closed = cost[to][0] > 0.0;
        for (int level = 0; level < 4; ++level) {
            const double length = cost[to][static_cast<std::size_t>(4 - level)];
            end.length += length;
            if (length > 0.0) end.hardest = level;
        }
        g_wayDown.ends.push_back(std::move(end));
    }
    static std::atomic<unsigned int> reports{0};
    if (reports.fetch_add(1) < 80) {
        std::string way;
        for (auto name = names.rbegin(); name != names.rend(); ++name) way += " " + *name;
        const auto& c = cost[goal];
        const auto metres = [](double v) { return std::to_string(static_cast<int>(v / 100.0)); };
        write_status("WAY DOWN: " + network.hubs[start].name + " -> " + network.hubs[goal].name +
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
    for (auto& [index, part] : g_wayDown.parts) {
        part.projected.clear();
        if (!camera) continue;
        for (const auto& p : part.line) {
            const bool ahead = camera->depth(p) > 1.0;
            part.projected.push_back(ahead ? camera->project(p) : Vector2D{1e12, 1e12});
        }
    }
}

// The mouse is on a hub. Let the game highlight the trails of the way down as if
// they belonged to a legend row: while it looks through the records, its list of
// rows is a single "terrain park" row of our own.
bool highlight_way_down(std::uintptr_t mapWidget) {
    std::uint8_t kind = 0;
    std::int32_t hub = -1, row = -1;
    if (g_easiestWay != 1 || !g_hubTargetReadable || !g_world.junctionsReady ||
        !read_at(mapWidget + kTargetKindOffset, kind) || kind != kAreaLabel ||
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
    static_assert(sizeof(Row) == 12);
    const auto list = mapWidget + kLegendRowCountOffset - 8;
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

    // The game dims every hub's name for a legend row. Bring back both ends.
    RC::Unreal::UObject* canvas = nullptr;
    std::vector<PlacedLabel> placed;
    if (!g_info.setOpacity || !g_info.setScale || !read_placed_labels(mapWidget, placed) ||
        !read_at(mapWidget + kMapLabelCanvasOffset, canvas) || !canvas ||
        !canvas->IsA(g_panelWidgetClass)) return true;
    const auto children = canvas_children(canvas);
    for (const auto& item : placed) {
        if (item.category != kAreaLabel ||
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
// Without an edge colour, the texts keep the one they have.
void colour_texts(RC::Unreal::UObject* widget, const std::array<float, 4>& fill,
                  const std::array<float, 4>* edge, int& changed, int depth) {
    if (!widget || depth > 6) return;
    if (widget->IsA(g_textBlockClass)) {
        std::vector<std::byte> font;
        if (!copy_text_font(widget, font)) return;
        if (edge)
            std::memcpy(font.data() + g_layout.fontOutlineColor, edge->data(), sizeof(float) * 4);
        set_text_style(widget, font, fill);
        ++changed;
        return;
    }
    if (!widget->IsA(g_panelWidgetClass)) return;
    std::int32_t count = 0;
    widget->ProcessEvent(g_getChildrenCountFn, &count);
    for (int i = 0; i < count && i < 16; ++i) {
        GetPanelChildParams child{i, 0, nullptr};
        widget->ProcessEvent(g_getChildAtFn, &child);
        if (child.result) colour_texts(child.result, fill, edge, changed, depth + 1);
    }
}

std::atomic<unsigned int> g_colourPasses{0};

void colour_trail_names(std::uintptr_t mapWidget) {
    if (g_nameColour != 1 || !g_layout.ready || !mapWidget) return;
    std::uintptr_t layer = 0, canvasAddress = 0;
    ArrayHeader strokes{};
    std::vector<PlacedLabel> placed;
    if (!read_at(mapWidget + kMapStrokeLayerOffset, layer) || !layer ||
        !read_at(mapWidget + kMapLabelCanvasOffset, canvasAddress) || !canvasAddress ||
        !read_at(layer + 0x328, strokes) || !strokes.data || strokes.num < 1 ||
        strokes.num > 16384 || strokes.max < strokes.num ||
        !read_placed_labels(mapWidget, placed)) return;
    auto* canvas = reinterpret_cast<RC::Unreal::UObject*>(canvasAddress);
    if (!canvas->IsA(g_panelWidgetClass)) return;
    std::unordered_map<std::int32_t, std::array<float, 4>> colours;
    for (int i = 0; i < strokes.num; ++i) {
        const auto record = strokes.data + static_cast<std::uintptr_t>(i) * 72;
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
        if (item.category != 1 || !facts || !facts->trail || colour == colours.end() ||
            child == children.end()) continue;
        // Inverted bowl names keep light letters and take a coloured outline.
        const bool outline = g_textStyle == TextStyle::Inverted && index_is_replaced_bowl(item.index);
        ++names;
        const auto &fill = outline ? g_lightColor : colour->second, &edge = outline ? colour->second : g_lightColor;
        colour_texts(child->second, fill, &edge, changed);
    }
    if (g_colourPasses.fetch_add(1) < 4)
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
    const auto parts = split_letters(ftext_to_string(
        text->GetValuePtrByPropertyNameInChain<RC::Unreal::FText>(STR("Text"))));
    if (parts.size() < 2 || parts.size() > 64) return false;
    // The game shrinks long names with a scale box around the text.
    const Vector2D textSize = desired_size(text);
    if (!(textSize.x > 1.0)) return false;
    const double scale = label.name == text ? 1.0 : label.nameWidth / textSize.x;
    if (!(scale > 0.3 && scale < 1.5)) return false;

    const bool horizontal = label.root->IsA(g_info.rowClass);
    label.row = create_plate_widget(g_info.rowClass, label.root);
    if (!label.row) return false;
    CanvasAddChildParams add{label.row, nullptr};
    label.root->ProcessEvent(g_info.addChild, &add);
    if (!add.result) {
        label.row = nullptr;
        return false;
    }
    std::uint8_t centre = kAlignCentre;
    add.result->ProcessEvent(horizontal ? g_info.centreInRow : g_info.centreInColumn, &centre);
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
    const auto move = [&](RC::Unreal::UObject* widget, const Vector2D& centre, const Vector2D& to) {
        Vector2D shift{to.x - corner.x - centre.x, to.y - corner.y - centre.y};
        widget->ProcessEvent(g_along.setTranslation, &shift);
    };
    const double start = kNameEndMargin + label.size.x - label.nameWidth; // after a kept dot
    for (const auto& letter : label.letters) {
        // Turn with a stretch of line, not with one point, so that neighbours agree.
        const double reach = std::max(letter.width, label.size.y) / 2;
        const Vector2D a = place.at(start + letter.along - reach);
        const Vector2D b = place.at(start + letter.along + reach);
        float angle = static_cast<float>(std::atan2(b.y - a.y, b.x - a.x) *
                                         180.0 / 3.14159265358979323846);
        letter.widget->ProcessEvent(g_along.setAngle, &angle);
        move(letter.widget, letter.centre, place.at(start + letter.along));
    }
    if (label.keepDot)
        move(label.dots.front().first, label.dotCentre,
             place.at(kNameEndMargin + label.dotSize.x / 2));
}

// Go back from separate letters to the whole name.
void show_whole_name(AlongLabel& label) {
    if (label.shown != AlongLabel::Shown::Curved) return;
    set_widget_visibility(label.row, kCollapsed);
    set_widget_visibility(label.name, kHitTestInvisible);
}

// Move every trail name onto its freshly projected line. Runs after a full map
// rebuild (settled) and after each camera movement; in both cases the game has
// just put its labels at their normal positions.
void update_along_labels(std::uintptr_t mapWidget, bool settled, bool logResult) {
    g_nameGaps.clear();
    if (g_alongLabels.empty() || mapWidget != g_alongMapWidget) return;
    std::vector<PlacedLabel> placed;
    std::uintptr_t layer = 0;
    if (!read_placed_labels(mapWidget, placed) ||
        !read_at(mapWidget + kMapStrokeLayerOffset, layer) || !layer) return;

    // Only touch widgets the game still lists: the label canvas owns those.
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
    RC::Unreal::UObject* canvas = nullptr;
    read_at(mapWidget + kMapLabelCanvasOffset, canvas);
    const auto legend = legend_area(mapWidget, canvas);
    if (legend) fixedBoxes.push_back(*legend);
    if (const auto slider = panel_area(distance_slider_panel(mapWidget), canvas)) fixedBoxes.push_back(*slider);

    // A trail split into several strokes uses the one with the most points.
    const auto strokes = read_stroke_paths(layer);
    std::unordered_map<std::int32_t, const StrokePath*> strokeByIndex;
    for (const auto* source : {&strokes, &bowl_name_paths()}) {
        for (const auto& stroke : *source) {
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
            double length = 0.0;
            if (const auto* stroke = stroke_of(label))
                for (std::size_t i = 1; i < stroke->points.size(); ++i)
                    length += std::hypot(stroke->points[i].x - stroke->points[i - 1].x,
                                         stroke->points[i].y - stroke->points[i - 1].y);
            slack[label.handle] = length / label.size.x;
        }
        std::stable_sort(g_alongLabels.begin(), g_alongLabels.end(),
            [&](const AlongLabel& a, const AlongLabel& b) {
                return slack[a.handle] < slack[b.handle]; });
    }

    AlongSurroundings around;
    around.viewport = map_viewport(mapWidget);
    std::optional<LineMap> lineMap;
    around.lines = [&]() -> const LineMap& {
        if (!lineMap) lineMap.emplace(strokes, around.viewport);
        return *lineMap;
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
        around.discs.clear();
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
                    for (const auto& disc : name_discs(choice.place, label.size))
                        around.discs.push_back(disc);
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
        g_nameGaps[label.sourceIndex] = choice.place.parts();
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
        float angle = static_cast<float>(std::atan2(gap.uy, gap.ux) * 180.0 / 3.14159265358979323846);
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
            " hidden_bowl_lines=" + std::to_string(g_hiddenBowlPaths.size()) +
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

// Collect the trail and lift labels of a newly rebuilt map and place them. A
// lift keeps its plate and icon; the whole label turns onto its line.
void rebuild_along_labels(std::uintptr_t mapWidget, std::uintptr_t sourceContext) {
    g_alongLabels.clear();
    g_nameGaps.clear();
    g_strokesInstalled = false;
    const bool liftsAlong = g_liftNamePosition == 1;
    if (!g_along.ready || !(g_trailNamePosition != 0 || liftsAlong) || !mapWidget || !sourceContext) return;
    if (mapWidget != g_alongMapWidget) g_alongFractions.clear();
    g_alongMapWidget = mapWidget;

    ArrayHeader geometry{};
    std::vector<PlacedLabel> placed;
    std::uintptr_t canvasAddress = 0;
    if (!read_at(sourceContext + 0x70, geometry) || !geometry.data || geometry.num < 1 ||
        geometry.num > kMaxSourceRecords || geometry.max < geometry.num ||
        !read_placed_labels(mapWidget, placed) ||
        !read_at(mapWidget + kMapLabelCanvasOffset, canvasAddress) || !canvasAddress) return;
    auto* canvas = reinterpret_cast<RC::Unreal::UObject*>(canvasAddress);
    if (!canvas->IsA(g_panelWidgetClass)) return;
    g_nameGapsShown = true;

    const auto childByIndex = canvas_children(canvas);
    for (const auto& item : placed) {
        std::uint8_t shape = 0xFF; // 0 = trail or bowl, 1 = lift
        if (item.category != 1 || item.index < 0 || item.index >= geometry.num ||
            !read_at(geometry.data + static_cast<std::uintptr_t>(item.index) * kSourceRecordBytes,
                     shape) ||
            !(shape == 0 ? g_trailNamePosition != 0 : shape == 1 && liftsAlong)) continue;
        const auto found = childByIndex.find(static_cast<std::uint32_t>(item.handle));
        if (found == childByIndex.end()) continue;
        AlongLabel label;
        label.handle = item.handle;
        label.sourceIndex = item.index;
        label.root = found->second;
        if (!contains_text(label.root) ||
            !read_at(reinterpret_cast<std::uintptr_t>(label.root) + g_layout.widgetSlot, label.slot) ||
            !label.slot || !label.slot->IsA(g_canvasSlotClass)) continue;
        if (shape == 0 && label.root->IsA(g_panelWidgetClass)) {
            std::int32_t parts = 0;
            label.root->ProcessEvent(g_getChildrenCountFn, &parts);
            for (int i = 0; i < parts && i < 8; ++i) {
                GetPanelChildParams child{i, 0, nullptr};
                label.root->ProcessEvent(g_getChildAtFn, &child);
                if (!child.result) continue;
                if (contains_text(child.result)) {
                    // Not a name on a plate, which has to stay straight.
                    if (g_trailNamePosition == kNamesCurved && !(g_textStyle == TextStyle::WhitePlate &&
                            index_is_replaced_bowl(item.index)) &&
                        (label.root->IsA(g_info.rowClass) || label.root->IsA(g_info.columnClass)))
                        label.name = child.result;
                    continue;
                }
                std::uint8_t visibility = 0;
                child.result->ProcessEvent(g_along.getVisibility, &visibility);
                label.dots.emplace_back(child.result, visibility);
            }
        }
        // Measure the same way the game measures its labels: first with the
        // dot (if it stays), then the name alone.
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
            // The game stacks a bowl's dot above its name. Put it to the left
            // instead, so that both follow the trail: the name's own centre
            // goes on the line and the dot is drawn beside it.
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
    update_along_labels(mapWidget, true, g_alongPasses.fetch_add(1) < 60);
}

// Called by the game every frame while the map is open. When the camera has
// moved it installs newly projected strokes and repositions its own labels.
using UpdateMapCameraFn = void(__fastcall*)(std::uintptr_t mapWidget, float deltaSeconds);
UpdateMapCameraFn g_originalUpdateMapCamera = nullptr;
void* g_updateMapCameraAddress = nullptr;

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
    List m_items, m_areas;
};
void hide_covered_labels(std::uintptr_t mapWidget);
void hide_covered_places(std::uintptr_t mapWidget);
void raise_summit_labels(std::uintptr_t mapWidget, std::uintptr_t sourceContext);
void read_resort_ground(std::uintptr_t mapWidget, std::uintptr_t sourceContext);
bool update_clean_view(std::uintptr_t mapWidget);
bool clean_view_hides_names();
bool update_distance_slider(std::uintptr_t mapWidget);
void update_way_panel(std::uintptr_t mapWidget);
void put_back_labels(std::uintptr_t mapWidget);

void update_area_sight(std::uintptr_t mapWidget);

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
    update_area_sight(mapWidget);
    update_ground_shading(mapWidget);
    const bool moved = g_strokesInstalled || slid;
    if (!moved && (g_alongLabels.empty() || mapWidget != g_alongMapWidget)) return;
    if (moved) hide_covered_labels(mapWidget);
    if (!g_alongLabels.empty() && mapWidget == g_alongMapWidget) {
        std::uintptr_t canvas = 0;
        std::uint8_t visibility = kCollapsed;
        g_nameGapsShown = read_at(mapWidget + kMapLabelCanvasOffset, canvas) && canvas &&
            read_at(canvas + g_along.visibilityOffset, visibility) &&
            visibility != kCollapsed && visibility != kHidden && !clean_view_hides_names();
        if (moved) update_along_labels(mapWidget, false, false);
    }
    if (moved) hide_covered_places(mapWidget);
    g_strokesInstalled = false;
}

// Run the final label styling pass after native rebuild has completed.
// The native function returns double and takes three pointer-sized arguments.
double __fastcall hooked_full_map_rebuild(std::uintptr_t mapWidget,
                                          std::uintptr_t a2,
                                          std::uintptr_t a3) {
    reload_visual_settings_if_changed();
    if (g_idLabelStyleEnabled) {
        std::lock_guard<std::mutex> lock(g_mapAttachmentMutex);
        g_mapAttachmentByObjectIndex.clear();
    }
    g_captureMapAttachments.store(g_idLabelStyleEnabled, std::memory_order_release);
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
    hide_covered_labels(mapWidget);
    g_captureMapAttachments.store(false, std::memory_order_release);
    if (g_idLabelStyleEnabled) {
        apply_id_label_style_pass(mapWidget, a2);
        // No stale widget pointers/object indexes should survive a rebuild.
        std::lock_guard<std::mutex> lock(g_mapAttachmentMutex);
        g_mapAttachmentByObjectIndex.clear();
    } else {
        apply_map_label_style_pass(mapWidget, "rebuild-end");
    }
    colour_trail_names(mapWidget);
    rebuild_along_labels(mapWidget, a2);
    hide_covered_places(mapWidget);
    return result;
}

// The StrokeLayer's circle markers come from its native-owned stroke records.
// Change only Num fields, AFTER map labels have been computed from the intact
// generator output. Preserve Data/Max, record count and source indexes so the
// game can still free all allocations normally and other trails remain intact.
int suppress_hidden_bowl_strokes(
    std::uintptr_t installedStrokeArray,
    const std::array<std::uint64_t, 8>& replacedIndices) {
    if (!installedStrokeArray) return -1;
    ArrayHeader strokes{};
    if (!read_at(installedStrokeArray, strokes) || !strokes.data || strokes.num < 0 ||
        strokes.num > 16384 || strokes.max < strokes.num) return -1;
    int suppressed = 0;
    constexpr std::int32_t zero = 0;
    for (int i = 0; i < strokes.num; ++i) {
        const auto record = strokes.data + static_cast<std::uintptr_t>(i) * 72;
        std::int32_t sourceIndex = -1;
        ArrayHeader points{}, flags{};
        if (!read_at(record + 0x38, sourceIndex) ||
            !read_at(record, points) || !read_at(record + 0x10, flags))
            return -1;
        if (sourceIndex < 0 || sourceIndex >= kMaxSourceRecords ||
            !(replacedIndices[static_cast<std::size_t>(sourceIndex) / 64] &
              (1ULL << (static_cast<std::size_t>(sourceIndex) % 64)))) continue;
        if (points.num < 0 || points.num > 4096 || points.max < points.num ||
            flags.num < 0 || flags.num > 4096 || flags.max < flags.num)
            return -1;
        if (!safe_copy(reinterpret_cast<void*>(record + 8), &zero, sizeof(zero)) ||
            !safe_copy(reinterpret_cast<void*>(record + 0x18), &zero, sizeof(zero)))
            return -1;
        ++suppressed;
    }
    return suppressed;
}

bool plausible_geometry(const std::vector<Vector3D>& p) {
    if (p.size() < 8 || p.size() > kMaxCenterlineBowlPoints) return false;
    for (const auto& q : p) {
        if (!std::isfinite(q.x) || !std::isfinite(q.y) || !std::isfinite(q.z)) return false;
        if (std::abs(q.x) > 1e9 || std::abs(q.y) > 1e9 || std::abs(q.z) > 1e9) return false;
    }
    return true;
}

// For each elevation slice through the perimeter, intersect the 3-D boundary
// edges with that Z level, then take the midpoint of the widest intersecting
// pair. This produces descending centreline vertices, without modifying world
// trails or needing a navmesh. It is an approximation for highly concave bowls.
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
        // Avoid apex/end degeneracy, so two boundary intersections are available.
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
    // Softly smooth XY, preserving strict top-to-bottom elevation order.
    std::vector<Vector3D> smooth = result;
    for (std::size_t i = 1; i + 1 < result.size(); ++i) {
        smooth[i].x = (result[i-1].x + 2 * result[i].x + result[i+1].x) * 0.25;
        smooth[i].y = (result[i-1].y + 2 * result[i].y + result[i+1].y) * 0.25;
    }
    // Reject impossible output rather than forwarding it to native renderer.
    for (const auto& p : smooth) {
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) return {};
    }
    return smooth;
}

// Check the *live* geometry-record fields before changing any data. A wrong
// table stride usually produces many invalid TArray headers or bool flags.
// This is intentionally tolerant of empty records and unknown shape types;
// individual bowls are still checked with plausible_geometry().
bool plausible_source_record_table(const std::vector<std::byte>& records,
                                   std::int32_t count, int& malformed) {
    malformed = 0;
    if (count < 1 || count > kMaxSourceRecords ||
        records.size() != static_cast<std::size_t>(count) * kSourceRecordBytes)
        return false;
    for (int i = 0; i < count; ++i) {
        const auto* record = records.data() + static_cast<std::size_t>(i) * kSourceRecordBytes;
        ArrayHeader points{};
        std::uint8_t closed = 0;
        std::memcpy(&points, record + 24, sizeof(points));
        std::memcpy(&closed, record + 40, sizeof(closed));
        if (closed > 1 || points.num < 0 || points.max < points.num ||
            points.max > 1000000 ||
            (points.num > 0 && (points.data < 0x10000 || (points.data & 7) != 0)))
            ++malformed;
    }
    return malformed <= std::max(3, count / 4);
}

// Every invocation is synchronous. Build private shallow copies of the source
// context + 144-byte record table, with owned centreline arrays. Never modify
// the game's actual input array, world geometry, or persistent resort data.
unsigned char __fastcall hooked_generator(std::uintptr_t mapWidget,
                                          std::uintptr_t sourceContext,
                                          unsigned char rebuildMode,
                                          std::uintptr_t output) {
    reload_visual_settings_if_changed();
    // This is the native map's dedicated LabelCanvas, not a global UMG panel.
    std::uintptr_t labelCanvas = 0;
    if (mapWidget && read_at(mapWidget + kMapLabelCanvasOffset, labelCanvas) && labelCanvas)
        g_activeLabelCanvas.store(labelCanvas, std::memory_order_release);
    // Native ID mode does not need per-record FText name extraction.
    if (!g_idLabelStyleEnabled) refresh_bowl_names(sourceContext);
    if (map_left_alone()) g_bowlRings.clear();
    if (!sourceContext || map_left_alone()) {
        publish_bowl_indices({});
        return g_original(mapWidget, sourceContext, rebuildMode, output);
    }

    ArrayHeader originals{};
    if (!read_at(sourceContext + 112, originals) || !originals.data ||
        originals.num < 5 || originals.num > kMaxSourceRecords ||
        originals.max < originals.num) {
        publish_bowl_indices({});
        return g_original(mapWidget, sourceContext, rebuildMode, output);
    }
    alignas(16) std::array<std::byte, kSourceContextBytes> context{};
    std::vector<std::byte> records(static_cast<std::size_t>(originals.num) * kSourceRecordBytes);
    if (!safe_copy(context.data(), reinterpret_cast<const void*>(sourceContext), context.size()) ||
        !safe_copy(records.data(), reinterpret_cast<const void*>(originals.data), records.size())) {
        publish_bowl_indices({});
        return g_original(mapWidget, sourceContext, rebuildMode, output);
    }

    int malformedSourceRecords = 0;
    if (!plausible_source_record_table(records, originals.num, malformedSourceRecords)) {
        publish_bowl_indices({});
        write_status("LAYOUT runtime source-record check failed: malformed=" +
                     std::to_string(malformedSourceRecords) +
                     " of " + std::to_string(originals.num) +
                     "; passing map through unchanged.");
        return g_original(mapWidget, sourceContext, rebuildMode, output);
    }
    std::vector<std::vector<Vector3D>> paths(static_cast<std::size_t>(originals.num));
    int bowlCount = 0, replaced = 0;
    std::array<std::uint64_t, 8> replacedIndices{};
    g_bowlRings.clear();
    g_parkRecords.clear();
    for (int i = 0; i < originals.num; ++i) {
        auto* record = records.data() + static_cast<std::size_t>(i) * kSourceRecordBytes;
        std::uint8_t shape = 0, closed = 0;
        ArrayHeader points{};
        std::memcpy(&shape, record, 1);
        std::memcpy(&points, record + 24, sizeof(points));
        std::memcpy(&closed, record + 40, 1);
        std::int32_t park = 0;
        std::memcpy(&park, record + 0x80, sizeof(park));
        if (park != 0) g_parkRecords.insert(i);
        // Closed multi-point records represent bowls; two-point shape-1
        // records represent lift paths in the supported native layout.
        if (shape != 0 || closed != 1 || points.num < 8 ||
            points.num > kMaxCenterlineBowlPoints || points.max < points.num ||
            !points.data) continue;
        ++bowlCount;
        std::vector<Vector3D> ring(static_cast<std::size_t>(points.num));
        if (!safe_copy(ring.data(), reinterpret_cast<const void*>(points.data),
                       ring.size() * sizeof(Vector3D)) || !plausible_geometry(ring)) continue;

        auto& path = paths[static_cast<std::size_t>(i)];
        path = slice_centerline(ring);
        if (path.size() < 2 || path.size() > 512) continue;

        if (shades_bowls(g_strokeStyle)) {
            constexpr std::size_t kMostPoints = 64; // plenty for a tinted area
            BowlRing outline{i, {}};
            const std::size_t step = (ring.size() + kMostPoints - 1) / kMostPoints;
            for (std::size_t k = 0; k < ring.size(); k += step) outline.points.push_back(ring[k]);
            g_bowlRings.push_back(std::move(outline));
        }
        const std::uintptr_t newData = reinterpret_cast<std::uintptr_t>(path.data());
        const auto newCount = static_cast<std::int32_t>(path.size());
        const std::uint8_t open = 0;
        std::memcpy(record + 24, &newData, sizeof(newData));
        std::memcpy(record + 32, &newCount, sizeof(newCount));
        std::memcpy(record + 36, &newCount, sizeof(newCount));
        std::memcpy(record + 40, &open, sizeof(open));
        ++replaced;
        replacedIndices[static_cast<std::size_t>(i) / 64] |=
            1ULL << (static_cast<std::size_t>(i) % 64);
    }

    auto patched = originals;
    patched.data = reinterpret_cast<std::uintptr_t>(records.data());
    patched.max = originals.num;
    std::memcpy(context.data() + 112, &patched, sizeof(patched));
    const auto call = g_mapCalls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (call <= 12) {
        write_status("Map call " + std::to_string(call) +
                     ": closed_bowls=" + std::to_string(bowlCount) +
                     ", replaced=" + std::to_string(replaced) +
                     ", view_mode=" + std::to_string(static_cast<int>(rebuildMode)));
    }
    // The original function consumes these arrays synchronously and generates
    // the game's own map stroke objects. All temporary storage is still alive.
    const auto result = g_original(mapWidget,
        reinterpret_cast<std::uintptr_t>(context.data()), rebuildMode, output);
    if (result != 0) {
        // CRITICAL: do not blank point arrays here. The parent map full-rebuild
        // function still reads them to place trail-name labels. Hidden-mode
        // suppression is deferred to hooked_install_map_strokes instead.
        publish_bowl_indices(replacedIndices);
        std::uintptr_t layer = 0;
        if (read_at(mapWidget + kMapStrokeLayerOffset, layer) && layer)
            g_mapStrokeLayer.store(layer, std::memory_order_release);
    } else {
        publish_bowl_indices({});
    }
    return result;
}

// Size of a reflected function's parameters, including its return value.
std::size_t parameter_bytes(RC::Unreal::UFunction* fn) {
    std::size_t end = 0;
    // Parameters are the function's own properties (no super class).
    for (RC::Unreal::FProperty* property : RC::Unreal::TFieldRange<RC::Unreal::FProperty>(
             fn, RC::Unreal::EFieldIterationFlags::IncludeDeprecated))
        end = std::max(end, static_cast<std::size_t>(property->GetOffset_Internal() +
                                                     property->GetSize()));
    return end;
}

// Look up what is needed to find the legend panel on screen. Optional: if
// anything is missing, names may be drawn over the legend.
void resolve_legend_functions() {
    const auto find = [](const wchar_t* path) {
        return RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UFunction*>(
            nullptr, nullptr, path);
    };
    g_along.getGeometry = find(L"/Script/UMG.Widget:GetCachedGeometry");
    g_along.getLocalSize = find(L"/Script/UMG.SlateBlueprintLibrary:GetLocalSize");
    g_along.localToAbsolute = find(L"/Script/UMG.SlateBlueprintLibrary:LocalToAbsolute");
    g_along.absoluteToLocal = find(L"/Script/UMG.SlateBlueprintLibrary:AbsoluteToLocal");
    g_along.slateLibrary = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UObject*>(
        nullptr, nullptr, STR("/Script/UMG.Default__SlateBlueprintLibrary"));
    auto* mapClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
        nullptr, nullptr, STR("/Script/SkiResortSimulator.ResortMapViewWidget"));
    auto* legend = mapClass ? mapClass->GetPropertyByNameInChain(STR("LegendPanel")) : nullptr;
    const std::size_t bytes = g_along.getGeometry ? parameter_bytes(g_along.getGeometry) : 0;
    if (!legend || !g_along.slateLibrary || !g_along.getLocalSize || !g_along.localToAbsolute ||
        !g_along.absoluteToLocal || bytes < 16 || bytes % 8 != 0 || bytes > 0xC0 ||
        parameter_bytes(g_along.getLocalSize) != bytes + sizeof(Vector2D) ||
        parameter_bytes(g_along.localToAbsolute) != bytes + 2 * sizeof(Vector2D) ||
        parameter_bytes(g_along.absoluteToLocal) != bytes + 2 * sizeof(Vector2D)) {
        write_status("WARNING: Legend panel lookup unavailable; trail names may cover the legend.");
        return;
    }
    g_along.legendOffset = static_cast<std::size_t>(legend->GetOffset_Internal());
    g_along.geometryBytes = bytes;
}

// Look up what shaded bowls and the trail register need. Each part is
// optional: without it the matching option has no effect.
struct MapTilt {
    RC::Unreal::UFunction* getPawn = nullptr;
    RC::Unreal::UClass* pawnClass = nullptr;
    bool ready = false;
    std::uintptr_t pawn = 0;
    std::size_t field = 0;           // the camera's pitch, yaw and roll, in degrees
    std::set<std::size_t> rejected;  // places that turned out to be something else
    bool confirmed = false;
    int trialFrames = 0;
    double trialFrom = 0.0, trialTo = 0.0;
    double base = 0.0;               // the game's own pitch
    double offset = 0.0;             // degrees added to it; more is flatter
    double written = 0.0;
    std::int32_t face = -1;
    POINT mouse{};
    bool dragging = false;
    int logs = 0, gameMoves = 0;
} g_tilt;

void resolve_world_functions() {
    using RC::Unreal::UObjectGlobals::StaticFindObject;
    const auto find = [](const wchar_t* path) {
        return StaticFindObject<RC::Unreal::UFunction*>(nullptr, nullptr, path);
    };
    const auto sized = [](RC::Unreal::UFunction* fn, std::size_t bytes) {
        return fn && parameter_bytes(fn) == bytes;
    };
    g_world.getOwningPlayer = find(L"/Script/UMG.Widget:GetOwningPlayer");
    g_world.getCameraManager = find(L"/Script/Engine.GameplayStatics:GetPlayerCameraManager");
    g_tilt.getPawn = find(L"/Script/Engine.Controller:K2_GetPawn");
    g_tilt.pawnClass = StaticFindObject<RC::Unreal::UClass*>(
        nullptr, nullptr, STR("/Script/SkiResortSimulator.SkiResortCameraPawn"));
    g_world.getCameraLocation = find(L"/Script/Engine.PlayerCameraManager:GetCameraLocation");
    g_world.getCameraRotation = find(L"/Script/Engine.PlayerCameraManager:GetCameraRotation");
    g_world.project = find(L"/Script/Engine.GameplayStatics:ProjectWorldToScreen");
    g_world.gameplay = StaticFindObject<RC::Unreal::UObject*>(
        nullptr, nullptr, STR("/Script/Engine.Default__GameplayStatics"));
    g_world.projectionReady = g_world.gameplay && sized(g_world.getOwningPlayer, 8) &&
        sized(g_world.getCameraManager, sizeof(CameraManagerParams)) &&
        sized(g_world.getCameraLocation, sizeof(Vector3D)) &&
        sized(g_world.getCameraRotation, sizeof(Vector3D)) &&
        sized(g_world.project, offsetof(ProjectParams, result) + 1);
    if (!g_world.projectionReady) {
        const auto bytes = [](RC::Unreal::UFunction* fn) {
            return fn ? std::to_string(parameter_bytes(fn)) : std::string("missing");
        };
        write_status("Projection lookups (parameter bytes): player=" + bytes(g_world.getOwningPlayer) +
                     " manager=" + bytes(g_world.getCameraManager) +
                     " location=" + bytes(g_world.getCameraLocation) +
                     " rotation=" + bytes(g_world.getCameraRotation) +
                     " project=" + bytes(g_world.project) +
                     " library=" + std::to_string(g_world.gameplay != nullptr));
    }

    g_tilt.ready = g_world.projectionReady && sized(g_tilt.getPawn, 8) && g_tilt.pawnClass;
    write_status(std::string("Map tilt: ") + (g_tilt.ready ? "ready" : "unavailable"));

    g_world.getSubsystem = find(L"/Script/Engine.SubsystemBlueprintLibrary:GetWorldSubsystem");
    g_world.subsystemLibrary = StaticFindObject<RC::Unreal::UObject*>(
        nullptr, nullptr, STR("/Script/Engine.Default__SubsystemBlueprintLibrary"));
    g_world.trailMapClass = StaticFindObject<RC::Unreal::UClass*>(
        nullptr, nullptr, STR("/Script/SkiResortSimulator.TrailMapSubsystem"));
    auto* info = StaticFindObject<RC::Unreal::UStruct*>(
        nullptr, nullptr, STR("/Script/SkiResortSimulator.TrailInfo"));
    auto* curve = StaticFindObject<RC::Unreal::UStruct*>(
        nullptr, nullptr, STR("/Script/SkiResortSimulator.TrailCurve"));
    // size 0 = do not check
    const auto field = [](RC::Unreal::UStruct* owner, const wchar_t* name, std::size_t size,
                          std::size_t& offset) {
        auto* property = owner ? owner->GetPropertyByNameInChain(name) : nullptr;
        if (!property || (size && static_cast<std::size_t>(property->GetSize()) != size)) return false;
        offset = static_cast<std::size_t>(property->GetOffset_Internal());
        return true;
    };
    std::size_t id = 1, start = 0;
    g_world.trailsReady = g_world.subsystemLibrary &&
        sized(g_world.getSubsystem, sizeof(WorldSubsystemParams)) &&
        field(g_world.trailMapClass, STR("RegisteredTrails"), 0x50, g_world.trails) &&
        field(info, STR("TrailId"), 4, id) && id == 0 &&
        field(info, STR("DisplayName"), 0, g_world.name) &&
        field(info, STR("Curve"), 0, g_world.curveStart) &&
        field(curve, STR("StartPoint"), sizeof(Vector3D), start) &&
        field(info, STR("bIsGroomed"), 1, g_world.groomed) &&
        field(info, STR("bNightSkiing"), 1, g_world.night);
    if (g_world.trailsReady) {
        if (!field(info, STR("Length"), sizeof(float), g_world.length)) g_world.length = 0;
        g_world.curveStart += start;
        g_world.trailSize = static_cast<std::size_t>(info->GetStructureSize());
        g_world.trailsReady = g_world.trailSize > g_world.night && g_world.trailSize % 8 == 0 &&
                              g_world.trailSize <= 0x1000;
    }
    auto* junction = StaticFindObject<RC::Unreal::UStruct*>(
        nullptr, nullptr, STR("/Script/SkiResortSimulator.TrailNode"));
    g_world.junctionsReady = g_world.trailsReady &&
        field(g_world.trailMapClass, STR("TrailNodes"), sizeof(ArrayHeader), g_world.junctions) &&
        field(junction, STR("WorldPosition"), sizeof(Vector3D), g_world.junctionPosition) &&
        field(junction, STR("ConnectedTrailIds"), sizeof(ArrayHeader), g_world.junctionTrails);
    if (g_world.junctionsReady) {
        g_world.junctionSize = static_cast<std::size_t>(junction->GetStructureSize());
        g_world.junctionsReady = g_world.junctionSize % 8 == 0 && g_world.junctionSize <= 0x400 &&
            g_world.junctionSize >= g_world.junctionTrails + sizeof(ArrayHeader) &&
            g_world.junctionSize >= g_world.junctionPosition + sizeof(Vector3D);
    }
    write_status(std::string("Trail junctions: ") + (g_world.junctionsReady ? "ready" : "unavailable") +
                 ", record=" + std::to_string(g_world.junctionSize) + " bytes");
    write_status(std::string("Piste-map lookups: projection=") +
                 (g_world.projectionReady ? "ready" : "unavailable") + ", trail register=" +
                 (g_world.trailsReady ? "ready" : "unavailable") +
                 ", trail record=" + std::to_string(g_world.trailSize) + " bytes");
}

// Look up what names along trails need beyond the bowl-label styling. Returns
// false (leaving the game's label positions alone) if anything is missing.
bool resolve_along_label_functions() {
    if (!g_layout.ready) return false;
    struct Lookup { RC::Unreal::UFunction** target; const wchar_t* path; std::size_t bytes; };
    const Lookup lookups[] = {
        {&g_along.setAngle, L"/Script/UMG.Widget:SetRenderTransformAngle", sizeof(float)},
        {&g_along.setPivot, L"/Script/UMG.Widget:SetRenderTransformPivot", sizeof(Vector2D)},
        {&g_along.setTranslation, L"/Script/UMG.Widget:SetRenderTranslation", sizeof(Vector2D)},
        {&g_along.setVisibility, L"/Script/UMG.Widget:SetVisibility", 1},
        {&g_along.getVisibility, L"/Script/UMG.Widget:GetVisibility", 1},
        {&g_along.prepass, L"/Script/UMG.Widget:ForceLayoutPrepass", 0},
        {&g_along.getDesiredSize, L"/Script/UMG.Widget:GetDesiredSize", sizeof(Vector2D)},
        {&g_along.setPosition, L"/Script/UMG.CanvasPanelSlot:SetPosition", sizeof(Vector2D)},
        {&g_along.getViewportSize, L"/Script/UMG.WidgetLayoutLibrary:GetViewportSize",
         sizeof(ViewportSizeParams)},
        {&g_along.getViewportScale, L"/Script/UMG.WidgetLayoutLibrary:GetViewportScale",
         offsetof(ViewportScaleParams, result) + sizeof(float)},
    };
    for (const auto& item : lookups) {
        *item.target = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UFunction*>(
            nullptr, nullptr, item.path);
        if (!*item.target || parameter_bytes(*item.target) != item.bytes) {
            std::string name;
            for (const wchar_t* c = item.path; *c; ++c) name.push_back(static_cast<char>(*c));
            write_status("WARNING: " + name + " missing or changed; trail names keep the "
                         "game's positions.");
            return false;
        }
    }
    g_along.layoutLibrary = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UObject*>(
        nullptr, nullptr, STR("/Script/UMG.Default__WidgetLayoutLibrary"));
    auto* widgetClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
        nullptr, nullptr, STR("/Script/UMG.Widget"));
    auto* visibility = widgetClass ? widgetClass->GetPropertyByNameInChain(STR("Visibility")) : nullptr;
    if (!g_along.layoutLibrary || !visibility) {
        write_status("WARNING: UMG layout library or Widget.Visibility missing; trail names "
                     "keep the game's positions.");
        return false;
    }
    g_along.visibilityOffset = static_cast<std::size_t>(visibility->GetOffset_Internal());
    resolve_legend_functions();
    return true;
}

// Read the UMG/Slate layouts that label styling depends on from reflection,
// and check that each reflected UMG function's parameters have the size the
// parameter buffers below assume. Any failure leaves label styling off (the
// map line features are unaffected) and logs what did not match.
bool resolve_engine_layout() {
    using RC::Unreal::FStructProperty;
    using RC::Unreal::UStruct;
    std::string failure;
    const auto fail = [&](const std::string& what) {
        if (failure.empty()) failure = what;
        return false;
    };
    // Offset (and optionally size) of a named property of a class or struct.
    const auto narrow = [](const wchar_t* text) {
        std::string out;
        for (; *text; ++text) out.push_back(*text < 128 ? static_cast<char>(*text) : '?');
        return out;
    };
    const auto field = [&](UStruct* owner, const wchar_t* name, std::size_t& offset,
                           std::size_t* size = nullptr, UStruct** inner = nullptr) {
        auto* property = owner ? owner->GetPropertyByNameInChain(name) : nullptr;
        if (!property) return fail("missing property " + narrow(name));
        offset = static_cast<std::size_t>(property->GetOffset_Internal());
        if (size) *size = static_cast<std::size_t>(property->GetSize());
        if (inner) {
            auto* asStruct = RC::Unreal::CastField<FStructProperty>(property);
            *inner = asStruct ? static_cast<UStruct*>(asStruct->GetStruct().Get()) : nullptr;
            if (!*inner) return fail("property is not a struct: " + narrow(name));
        }
        return true;
    };
    const auto cls = [](const wchar_t* path) {
        return RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(nullptr, nullptr, path);
    };
    auto* widgetTreeClass = cls(STR("/Script/UMG.WidgetTree"));
    auto* widgetClass = cls(STR("/Script/UMG.Widget"));

    EngineLayout layout{};
    UStruct* fontStruct = nullptr;
    UStruct* fontOutline = nullptr;
    UStruct* brushStruct = nullptr;
    UStruct* tintStruct = nullptr;
    UStruct* brushOutline = nullptr;
    std::size_t fontOutlineOffset = 0, outlineSizeOffset = 0, outlineColorOffset = 0;
    std::size_t tintOffset = 0, specifiedOffset = 0, ruleOffset = 0;
    std::size_t brushOutlineOffset = 0, radiiOffset = 0, widthOffset = 0;
    std::size_t ignored = 0;
    bool ok =
        field(g_userWidgetClass, STR("WidgetTree"), layout.userWidgetTree) &&
        field(widgetTreeClass, STR("RootWidget"), layout.widgetTreeRoot) &&
        field(widgetClass, STR("Slot"), layout.widgetSlot) &&
        field(g_canvasSlotClass, STR("LayoutData"), layout.slotLayout, &layout.slotLayoutSize) &&
        field(g_canvasSlotClass, STR("bAutoSize"), layout.slotAutoSize) &&
        field(g_canvasSlotClass, STR("ZOrder"), layout.slotZOrder) &&
        field(g_textBlockClass, STR("Font"), ignored, &layout.fontSize, &fontStruct) &&
        field(fontStruct, STR("OutlineSettings"), fontOutlineOffset, nullptr, &fontOutline) &&
        field(fontOutline, STR("OutlineSize"), outlineSizeOffset) &&
        field(fontOutline, STR("OutlineColor"), outlineColorOffset) &&
        field(g_borderClass, STR("Background"), ignored, &layout.brushSize, &brushStruct) &&
        field(brushStruct, STR("TintColor"), tintOffset, nullptr, &tintStruct) &&
        field(tintStruct, STR("SpecifiedColor"), specifiedOffset) &&
        field(tintStruct, STR("ColorUseRule"), ruleOffset) &&
        field(brushStruct, STR("DrawAs"), layout.brushDrawAs) &&
        field(brushStruct, STR("OutlineSettings"), brushOutlineOffset, nullptr, &brushOutline) &&
        field(brushOutline, STR("CornerRadii"), radiiOffset, &layout.brushCornerRadiiSize) &&
        field(brushOutline, STR("Width"), widthOffset);
    if (ok) {
        layout.fontOutlineSize = fontOutlineOffset + outlineSizeOffset;
        layout.fontOutlineColor = fontOutlineOffset + outlineColorOffset;
        layout.brushTintColor = tintOffset + specifiedOffset;
        layout.brushTintRule = tintOffset + ruleOffset;
        layout.brushCornerRadii = brushOutlineOffset + radiiOffset;
        layout.brushOutlineWidth = brushOutlineOffset + widthOffset;
        // Every write into the font and brush buffers must fit inside them,
        // and FSlateColor must still be colour + rule (SlateColorParam).
        ok = (layout.fontSize >= layout.fontOutlineColor + 16 &&
              layout.fontSize >= layout.fontOutlineSize + 4 && layout.fontSize <= 0x400 &&
              layout.brushSize >= layout.brushTintColor + 16 &&
              layout.brushSize > layout.brushTintRule && layout.brushSize > layout.brushDrawAs &&
              layout.brushSize >= layout.brushCornerRadii + layout.brushCornerRadiiSize &&
              layout.brushSize >= layout.brushOutlineWidth + 4 && layout.brushSize <= 0x400 &&
              layout.slotLayoutSize > 0 && layout.slotLayoutSize <= 0x200 &&
              specifiedOffset == 0 && ruleOffset == offsetof(SlateColorParam, colorUseRule))
            || fail("unexpected font/brush/slate-colour layout");
    }
    // Parameter sizes of every reflected UMG function the plugin calls.
    const auto params = [&](RC::Unreal::UFunction* fn, const char* name, std::size_t expected) {
        if (!fn) return fail(std::string("missing function ") + name);
        const std::size_t end = parameter_bytes(fn);
        if (end != expected)
            return fail(std::string(name) + " parameters are " + std::to_string(end) +
                        " bytes, expected " + std::to_string(expected));
        return true;
    };
    ok = ok &&
        params(g_setFontFn, "TextBlock.SetFont", layout.fontSize) &&
        params(g_setColorFn, "TextBlock.SetColorAndOpacity", sizeof(SlateColorParam)) &&
        params(g_getParentFn, "Widget.GetParent", sizeof(void*)) &&
        params(g_getChildrenCountFn, "PanelWidget.GetChildrenCount", sizeof(std::int32_t)) &&
        params(g_getChildAtFn, "PanelWidget.GetChildAt", sizeof(GetPanelChildParams)) &&
        params(g_panelRemoveChildFn, "PanelWidget.RemoveChild",
               offsetof(RemoveChildParams, result) + 1) &&
        params(g_canvasAddChildFn, "CanvasPanel.AddChildToCanvas", sizeof(CanvasAddChildParams)) &&
        params(g_borderSetContentFn, "ContentWidget.SetContent", sizeof(CanvasAddChildParams)) &&
        params(g_borderSetBrushFn, "Border.SetBrush", layout.brushSize) &&
        params(g_borderSetPaddingFn, "Border.SetPadding", sizeof(MarginParam)) &&
        params(g_canvasSlotSetLayoutFn, "CanvasPanelSlot.SetLayout", layout.slotLayoutSize) &&
        params(g_canvasSlotSetAutoSizeFn, "CanvasPanelSlot.SetAutoSize", 1) &&
        params(g_canvasSlotSetZOrderFn, "CanvasPanelSlot.SetZOrder", sizeof(std::int32_t));
    if (!ok) {
        write_status("WARNING: Engine layout check failed (" + failure +
                     "); bowl label styling disabled. Map lines are unaffected.");
        return false;
    }
    layout.ready = true;
    g_layout = layout;
    const auto hex = [](std::size_t v) { std::ostringstream ss; ss << "0x" << std::hex << v; return ss.str(); };
    write_status("Engine layout from reflection: WidgetTree=" + hex(layout.userWidgetTree) +
                 " Root=" + hex(layout.widgetTreeRoot) + " Slot=" + hex(layout.widgetSlot) +
                 " CanvasSlot=" + hex(layout.slotLayout) + "/" + hex(layout.slotAutoSize) +
                 "/" + hex(layout.slotZOrder) + " Font=" + hex(layout.fontSize) +
                 " Brush=" + hex(layout.brushSize) + "; 13 UMG parameter checks passed.");
    return true;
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
    std::uint64_t shape = 0; // fingerprint of the outlines that are laid out
    bool active = false;
    int idleTicks = 0, frames = 0;
    double milliseconds = 0.0, longest = 0.0;
    std::size_t next = 0; // whose turn it is when there is more work than time
    int cuts = 0;
    GroundObject changedMaterial; // its depth test is switched on while the map is open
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

RC::Unreal::FBoolProperty* ground_flag(RC::Unreal::UObject* material, const wchar_t* name) {
    return RC::Unreal::CastField<RC::Unreal::FBoolProperty>(material->GetPropertyByNameInChain(name));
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
        if (auto* flag = ground_flag(g_ground.changedMaterial.object, STR("bDisableDepthTest"))) {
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
// The game has lists of areas, lifts and trails for each face of the resort. It
// shows those names even with a mountain in front, but never the others. Two
// settings change the lists while the map is built: area and lift names can be
// listed on every face, and whatever is behind a mountain can be left out. Names
// that go behind a mountain while the camera moves are hidden as well; the game
// decides again which labels show each time the camera moves.
// The game calls these areas hubs, and so do the settings.
enum class LabelKind { Area, Lift, Trail };
struct CheckedLabel {
    std::uint64_t handle = 0;
    RC::Unreal::UObject* widget = nullptr;
    LabelKind kind = LabelKind::Area;
    Vector3D low{}, high{}; // a hub's box
    bool ticketOffice = false;
};
// Labels raised above their summit, and plain hub labels that make way for those.
std::unordered_set<std::uint64_t> g_raisedSummits, g_yieldingHubs;
std::vector<CheckedLabel> g_checkedLabels;
std::uintptr_t g_checkedMapWidget = 0;

bool hides_covered() { return g_coveredLines == 1; }
std::unordered_map<std::uint64_t, float> g_terrainHeights; // corners of a coarse grid

std::unordered_map<std::uint64_t, float> g_edgeHeights; // every 5 m, only where the terrain ends

// The exact height for finding where the terrain ends; 0 past the end.
double edge_height(RC::Unreal::UObject* context, double x, double y) {
    constexpr double kCell = 500.0;
    const auto column = static_cast<std::int32_t>(std::floor(x / kCell));
    const auto row = static_cast<std::int32_t>(std::floor(y / kCell));
    const auto key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(column)) << 32) |
                     static_cast<std::uint32_t>(row);
    if (g_edgeHeights.size() > 200000) g_edgeHeights.clear();
    const auto [entry, added] = g_edgeHeights.try_emplace(key, 0.f);
    if (added) entry->second = static_cast<float>(ground_height(context, column * kCell, row * kCell));
    return entry->second;
}

// Terrain height from that grid; nothing where the game has no terrain.
std::optional<double> coarse_height(RC::Unreal::UObject* context, double x, double y) {
    constexpr double kCell = 4000.0; // 40 m
    const double column = std::floor(x / kCell), row = std::floor(y / kCell);
    const auto corner = [&](double c, double r) {
        const auto key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(static_cast<std::int32_t>(c))) << 32) |
                         static_cast<std::uint32_t>(static_cast<std::int32_t>(r));
        const auto [entry, added] = g_terrainHeights.try_emplace(key, 0.f);
        if (added) entry->second = static_cast<float>(ground_height(context, c * kCell, r * kCell));
        return static_cast<double>(entry->second);
    };
    const double a = corner(column, row), b = corner(column + 1, row);
    const double c = corner(column, row + 1), d = corner(column + 1, row + 1);
    if (a == 0.0 || b == 0.0 || c == 0.0 || d == 0.0) return std::nullopt;
    const double u = x / kCell - column, v = y / kCell - row;
    return (a * (1 - u) + b * u) * (1 - v) + (c * (1 - u) + d * u) * v;
}

// Whether terrain rises more than `margin` above the line of sight to a place.
bool behind_terrain(RC::Unreal::UObject* context, const Vector3D& from, const Vector3D& to,
                    double margin) {
    constexpr double kStep = 3000.0; // look at the terrain every 30 m
    constexpr double kNear = 6000.0; // the place's own slope does not count
    const double distance = std::hypot(to.x - from.x, to.y - from.y);
    if (!std::isfinite(distance) || distance > 1e7) return false;
    for (double at = distance - kNear; at > kStep; at -= kStep) {
        const double part = at / distance;
        const auto height = coarse_height(context, from.x + (to.x - from.x) * part,
                                          from.y + (to.y - from.y) * part);
        if (height && *height > from.z + (to.z - from.z) * part + margin) return true;
    }
    return false;
}

// Where the park trails are on the map now, and which of their points are in sight.
void update_area_sight(std::uintptr_t mapWidget) {
    g_parkLines.clear();
    std::uintptr_t layer = 0;
    if ((g_coveredLines != 1 && !g_farLimit.on) || g_parkRecords.empty() ||
        !read_at(mapWidget + kMapStrokeLayerOffset, layer) || !layer) return;
    for (auto& path : read_stroke_paths(layer))
        if (g_parkRecords.count(path.index))
            g_parkLines.push_back({std::move(path.points), std::move(path.visible)});
    static bool logged = false;
    if (!logged && !g_parkLines.empty()) {
        logged = true;
        write_status("PARKS: " + std::to_string(g_parkRecords.size()) + " park trails, " +
                     std::to_string(g_parkLines.size()) + " drawn");
    }
}

constexpr double kRidgeMargin = 500.0; // 5 m, so that names do not flicker on a ridge
// Areas count as seen from 20 m above the ground: their rooftops.
Vector3D rooftops(const Vector3D& ground) { return {ground.x, ground.y, ground.z + 2000.0}; }

bool has_ticket_office(std::uintptr_t area) {
    Guid id{};
    if (!read_at(area, id)) return false;
    const auto found = g_areaCapabilities.find(id);
    return found != g_areaCapabilities.end() && (found->second & kTicketOffice);
}

// The part of a hub that can be seen, from 0 to 1: of its area or of its buildings,
// whichever is less. The area often takes in a lot of open slope around them.
double hub_in_sight(RC::Unreal::UObject* context, const Vector3D& eye, const Vector3D& low,
                    const Vector3D& high) {
    constexpr int kSide = 5;
    int seen = 0, known = 0;
    for (int i = 0; i < kSide; ++i)
        for (int j = 0; j < kSide; ++j) {
            const double x = low.x + (high.x - low.x) * (i + 0.5) / kSide;
            const double y = low.y + (high.y - low.y) * (j + 0.5) / kSide;
            const auto ground = coarse_height(context, x, y);
            if (!ground) continue;
            ++known;
            if (!behind_terrain(context, eye, {x, y, *ground + 400.0}, 0.0)) ++seen;
        }
    const double area = known ? static_cast<double>(seen) / known : 1.0;
    seen = known = 0;
    for (const auto& place : g_buildingPlaces) {
        if (place.x < low.x || place.x > high.x || place.y < low.y || place.y > high.y) continue;
        ++known;
        if (!behind_terrain(context, eye, {place.x, place.y, place.z + 500.0}, 0.0)) ++seen;
    }
    return known ? std::min(area, static_cast<double>(seen) / known) : area;
}

// A hub with a ticket office is a place with buildings all over it: it needs
// about half of it in sight. Others are small and count by their middle. `before`:
// already hidden, so that a label does not flicker.
bool hub_covered(RC::Unreal::UObject* context, const Vector3D& eye, const Vector3D& centre,
                 const Vector3D& low, const Vector3D& high, bool ticketOffice, bool before) {
    if (ticketOffice) return hub_in_sight(context, eye, low, high) < (before ? 0.60 : 0.50);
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

// Log what was covered, when that changes.
struct SightReport {
    const char* title;
    std::string last, covered;
    int lines = 0;
    void begin() { covered.clear(); }
    void note(std::uintptr_t nameText) {
        if (!covered.empty()) covered += ", ";
        for (const wchar_t c : ftext_to_label_name(reinterpret_cast<const RC::Unreal::FText*>(nameText)))
            covered += c < 128 ? static_cast<char>(c) : '?';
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
    constexpr std::size_t kFaceItemsOffset = 0x40, kFaceAreasOffset = 0x50, kAreaNameOffset = 0x78;
    static SightReport areaReport{"HUBS"}, liftReport{"LIFTS"};
    g_terrainHeights.clear(); // the terrain may have been reshaped
    g_edgeHeights.clear();
    ArrayHeader faces{};
    std::int32_t face = -1;
    if (!hides_covered() || !g_faceListsKnown || !g_ground.terrain ||
        !g_ground.height || !mapWidget || !sourceContext ||
        !read_at(sourceContext + kFacesOffset, faces) ||
        !read_at(sourceContext + kCurrentFaceOffset, face) || !faces.data || faces.num < 1 ||
        faces.num > 64 || faces.max < faces.num || face < 0 || face >= faces.num) return;
    const auto camera = map_camera(mapWidget);
    if (!camera) return;
    auto* context = reinterpret_cast<RC::Unreal::UObject*>(mapWidget);
    const auto faceAddress = faces.data + static_cast<std::uintptr_t>(face) * kFaceBytes;
    // The records and the face's list of them; false if anything looks wrong.
    const auto read_lists = [&](std::size_t recordsOffset, std::size_t listOffset, std::int32_t most,
                                ArrayHeader& records, ArrayHeader& listed, std::set<std::int32_t>& before) {
        if (!read_at(sourceContext + recordsOffset, records) || !records.data || records.num < 1 ||
            records.num > most || records.max < records.num ||
            !read_at(faceAddress + listOffset, listed)) return false;
        const auto indices = read_face_list(listed, records.num);
        if (!indices) return false;
        before.insert(indices->begin(), indices->end());
        return true;
    };

    ArrayHeader areas{}, listedAreas{};
    std::set<std::int32_t> before;
    if (read_lists(kAreaRecordsOffset, kFaceAreasOffset, 1024, areas, listedAreas, before)) {
        bool readable = true;
        areaReport.begin();
        for (std::int32_t i = 0; i < areas.num && readable; ++i) {
            if (!before.count(i)) continue;
            const auto record = areas.data + static_cast<std::uintptr_t>(i) * kAreaRecordBytes;
            Vector3D low{}, high{};
            readable = read_at(record + kAreaBoxOffset, low) &&
                       read_at(record + kAreaBoxOffset + sizeof(Vector3D), high);
            if (!readable) break;
            Vector3D place{(low.x + high.x) / 2, (low.y + high.y) / 2, 0.0};
            place.z = ground_height(context, place.x, place.y);
            const bool ticketOffice = has_ticket_office(record);
            const bool hidden =
                hub_covered(context, camera->origin, place, low, high, ticketOffice, false);
            if (static std::atomic<unsigned int> reports{0}; ticketOffice && reports.fetch_add(1) < 400)
                write_status("HUB " + std::to_string(i) + " in sight: " + std::to_string(static_cast<int>(
                    100.0 * hub_in_sight(context, camera->origin, low, high))) + "% of " +
                    std::to_string(static_cast<int>((high.x - low.x) / 100.0)) + "x" +
                    std::to_string(static_cast<int>((high.y - low.y) / 100.0)) + "m" + (hidden ? ", hidden" : ""));
            if (hidden) areaReport.note(record + kAreaNameOffset);
            else m_areas.indices.push_back(i);
        }
        if (readable) {
            areaReport.end(face);
            replace(m_areas, faceAddress + kFaceAreasOffset, listedAreas);
        }
    }

    // Trails and lifts share a list.
    ArrayHeader items{}, listedItems{};
    before.clear();
    if (!read_lists(0x70, kFaceItemsOffset, kMaxSourceRecords, items, listedItems, before))
        return;
    liftReport.begin();
    for (std::int32_t i = 0; i < items.num; ++i) {
        const auto record = items.data + static_cast<std::uintptr_t>(i) * kSourceRecordBytes;
        if (!before.count(i)) continue;
        std::uint8_t shape = 0xFF; // 0 = trail or bowl, 1 = lift
        ArrayHeader points{};
        std::vector<Vector3D> path;
        if (read_at(record, shape) && shape <= 1 && read_at(record + 0x18, points) && points.data &&
            points.num >= 2 && points.num <= 4096 && points.max >= points.num) {
            path.resize(static_cast<std::size_t>(points.num));
            if (!safe_copy(path.data(), reinterpret_cast<const void*>(points.data),
                           path.size() * sizeof(Vector3D))) path.clear();
        }
        const bool lift = shape == 1;
        const bool seen = path.empty() || line_in_sight(context, camera->origin, path, lift ? 2 : 1);
        if (seen) m_items.indices.push_back(i);
        if (lift && !seen) liftReport.note(record + kSourceRecordNameOffset);
    }
    liftReport.end(face);
    replace(m_items, faceAddress + kFaceItemsOffset, listedItems);
}

LabelsInSight::~LabelsInSight() {
    for (const auto* list : {&m_items, &m_areas})
        if (list->address)
            std::memcpy(reinterpret_cast<void*>(list->address), &list->original, sizeof(list->original));
}

// Collect the labels of a newly rebuilt map that may have to be hidden.
void find_checked_labels(std::uintptr_t mapWidget, std::uintptr_t sourceContext) {
    g_checkedLabels.clear();
    g_coveredLabels.clear();
    g_checkedMapWidget = mapWidget;
    std::vector<PlacedLabel> placed;
    ArrayHeader items{}, areas{};
    RC::Unreal::UObject* canvas = nullptr;
    if ((!hides_covered() && g_raisedSummits.empty() && map_left_alone()) || !g_along.ready || !g_ground.terrain || !g_ground.height || !mapWidget ||
        !sourceContext || !read_at(sourceContext + 0x70, items) || !read_placed_labels(mapWidget, placed) ||
        !read_at(mapWidget + kMapLabelCanvasOffset, canvas) || !canvas ||
        !canvas->IsA(g_panelWidgetClass)) return;
    if (!read_at(sourceContext + kAreaRecordsOffset, areas) || areas.num < 0 || areas.num > 1024 ||
        areas.max < areas.num) areas = {};
    const auto children = canvas_children(canvas);
    for (const auto& item : placed) {
        LabelKind kind = LabelKind::Area;
        if (item.category == kLineLabel) {
            std::uint8_t shape = 0xFF;
            if (!items.data || item.index < 0 || item.index >= items.num ||
                !read_at(items.data + static_cast<std::uintptr_t>(item.index) * kSourceRecordBytes, shape) ||
                shape > 1) continue;
            kind = shape == 1 ? LabelKind::Lift : LabelKind::Trail;
        } else if (item.category != kAreaLabel) {
            continue;
        }
        const auto child = children.find(static_cast<std::uint32_t>(item.handle));
        if (child == children.end()) continue;
        CheckedLabel label{item.handle, child->second, kind};
        if (kind == LabelKind::Area && areas.data && item.index >= 0 && item.index < areas.num) {
            const auto area = areas.data + static_cast<std::uintptr_t>(item.index) * kAreaRecordBytes;
            label.ticketOffice = read_at(area + kAreaBoxOffset, label.low) &&
                                 read_at(area + kAreaBoxOffset + sizeof(Vector3D), label.high) &&
                                 has_ticket_office(area);
        }
        g_checkedLabels.push_back(label);
    }
}

// Call `use` with each label to check that the game still lists: those widgets exist.
template<class Use>
void each_checked_label(std::uintptr_t mapWidget, const Use& use) {
    std::vector<PlacedLabel> placed;
    if (g_checkedLabels.empty() || mapWidget != g_checkedMapWidget) return;
    const auto camera = map_camera(mapWidget);
    if (!camera || !read_placed_labels(mapWidget, placed)) return;
    std::unordered_map<std::uint64_t, const CheckedLabel*> known;
    for (const auto& label : g_checkedLabels) known[label.handle] = &label;
    for (const auto& item : placed)
        if (const auto found = known.find(item.handle); found != known.end())
            use(item, *found->second, camera->origin);
}

// Hide areas behind terrain, and names whose line is (almost) all behind terrain.
// Names along lines are placed after this, around the labels that are left.
void hide_covered_labels(std::uintptr_t mapWidget) {
    constexpr double kEnough = 0.1; // part of a line that has to be in sight
    auto* context = reinterpret_cast<RC::Unreal::UObject*>(mapWidget);
    std::uintptr_t layer = 0;
    std::unordered_map<std::int32_t, std::pair<double, double>> lengths; // in sight, in all
    if (!g_checkedLabels.empty() &&
        read_at(mapWidget + kMapStrokeLayerOffset, layer) && layer) {
        const auto strokes = read_stroke_paths(layer);
        for (const auto* source : {&strokes, &bowl_name_paths()})
            for (const auto& stroke : *source) {
                auto& [seen, all] = lengths[stroke.index];
                for (std::size_t i = 1; i < stroke.points.size(); ++i) {
                    const double length = std::hypot(stroke.points[i].x - stroke.points[i - 1].x,
                                                     stroke.points[i].y - stroke.points[i - 1].y);
                    all += length;
                    if (stroke.visible[i - 1] && stroke.visible[i]) seen += length;
                }
            }
    }
    std::vector<LabelBox> summits; // the raised labels in sight
    const auto each_kind = [&](bool yielding, const auto& use) {
        each_checked_label(mapWidget, [&](const PlacedLabel& item, const CheckedLabel& label,
                                          const Vector3D& eye) {
            if ((g_yieldingHubs.count(item.handle) != 0) == yielding) use(item, label, eye);
        });
    };
    const auto check = [&](const PlacedLabel& item, const CheckedLabel& label, const Vector3D& eye) {
        bool covered = label.kind == LabelKind::Area &&
                       g_farLimit.shown(item.anchor.x, item.anchor.y) < 0.5;
        if (covered || (!hides_covered() && (!g_farLimit.on || label.kind == LabelKind::Area))) {
            // Only make room for the summits.
        } else if (label.kind == LabelKind::Area) {
            const bool before = g_coveredLabels.count(item.handle) != 0;
            covered = hub_covered(context, eye, item.anchor, label.low, label.high, label.ticketOffice, before);
        } else if (const auto line = lengths.find(item.index); line != lengths.end()) {
            covered = line->second.first < line->second.second * kEnough;
        }
        if (!covered && g_raisedSummits.count(item.handle)) summits.push_back(item.box);
        if (!covered && g_yieldingHubs.count(item.handle))
            covered = std::any_of(summits.begin(), summits.end(), [&](const LabelBox& box) {
                return box.left < item.box.right && item.box.left < box.right &&
                       box.top < item.box.bottom && item.box.top < box.bottom; });
        if (covered) {
            g_coveredLabels.insert(item.handle);
            set_widget_visibility(label.widget, kHidden);
        } else {
            g_coveredLabels.erase(item.handle);
        }
    };
    each_kind(false, check); // the summits first
    each_kind(true, check);
}

// A name that was not put along its line stays at the game's place for it. Hide it
// if that place is behind terrain, or under the label of a summit.
void hide_covered_places(std::uintptr_t mapWidget) {
    std::vector<LabelBox> summits;
    each_checked_label(mapWidget, [&](const PlacedLabel& item, const CheckedLabel&, const Vector3D&) {
        if (g_raisedSummits.count(item.handle) && !g_coveredLabels.count(item.handle))
            summits.push_back(item.box);
    });
    const auto under_summit = [&](const LabelBox& a) {
        return std::any_of(summits.begin(), summits.end(), [&](const LabelBox& b) {
            return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom; });
    };
    auto* context = reinterpret_cast<RC::Unreal::UObject*>(mapWidget);
    each_checked_label(mapWidget, [&](const PlacedLabel& item, const CheckedLabel& label,
                                      const Vector3D& eye) {
        if (label.kind != LabelKind::Area && !g_nameGaps.count(item.index) &&
            !g_coveredLabels.count(item.handle) &&
            (under_summit(item.box) || g_farLimit.shown(item.anchor.x, item.anchor.y) < 0.5 ||
             (hides_covered() && behind_terrain(context, eye, item.anchor, kRidgeMargin))))
            set_widget_visibility(label.widget, kHidden);
    });
}

// --- Slopes that face away ------------------------------------------------------
// From high up you look over a ridge at the slope behind it. The trails there are
// in sight, but so flattened that they run together and seem to belong to the near
// side. Fade a trail where the ground falls away from the camera and is seen at a
// narrow angle. Lifts keep their strength.
struct GroundPoint { Vector3D place{}; double slopeX = 0.0, slopeY = 0.0; };
struct TrailGround { int points = 0; Vector3D first{}, last{}; std::vector<GroundPoint> line; };
std::unordered_map<std::int32_t, TrailGround> g_trailGround; // by source-record index
std::vector<Vector3D> g_resortPoints; // spread over all trails and lifts
std::unordered_map<std::int32_t, std::vector<Vector3D>> g_itemLines; // a point every 25 m at most
std::atomic<unsigned int> g_facingLogs{0};

// Before the map is built: the slope of the ground along every trail.
void read_resort_ground(std::uintptr_t mapWidget, std::uintptr_t sourceContext) {
    constexpr double kStep = 2500.0, kReach = 6000.0; // a point every 25 m, slopes over 120 m
    g_resortPoints.clear();
    g_itemLines.clear();
    ArrayHeader items{};
    if (map_left_alone() || !g_ground.terrain || !g_ground.height || !mapWidget || !sourceContext ||
        !read_at(sourceContext + 0x70, items) || !items.data || items.num < 1 ||
        items.num > kMaxSourceRecords || items.max < items.num) return g_trailGround.clear();
    auto* context = reinterpret_cast<RC::Unreal::UObject*>(mapWidget);
    std::unordered_map<std::int32_t, TrailGround> result;
    for (std::int32_t i = 0; i < items.num; ++i) {
        const auto record = items.data + static_cast<std::uintptr_t>(i) * kSourceRecordBytes;
        ArrayHeader points{};
        std::uint8_t shape = 0xFF, ringed = 0;
        if (!read_at(record, shape) || shape > 1 || !read_at(record + 24, points) ||
            !read_at(record + 40, ringed) || !points.data || points.num < 2 || points.num > 16384 ||
            points.max < points.num) continue;
        std::vector<Vector3D> line(static_cast<std::size_t>(points.num));
        if (!safe_copy(line.data(), reinterpret_cast<const void*>(points.data),
                       line.size() * sizeof(Vector3D))) continue;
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
            known->second.points == points.num &&
            std::memcmp(&known->second.first, &line.front(), sizeof(Vector3D)) == 0 &&
            std::memcmp(&known->second.last, &line.back(), sizeof(Vector3D)) == 0) {
            result[i] = std::move(known->second);
            continue;
        }
        trail.points = points.num;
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
    const double level = std::hypot(dx, dy), distance = std::hypot(level, dz);
    if (!(level > 1.0)) return 0.0;
    // How steeply the ground rises towards the camera: that is, falls away from it.
    const double away = (ground.slopeX * dx + ground.slopeY * dy) / level;
    // The sine of the angle at which the ground is seen.
    const double seen = (dz - ground.slopeX * dx - ground.slopeY * dy) /
                        (distance * std::sqrt(1.0 + ground.slopeX * ground.slopeX + ground.slopeY * ground.slopeY));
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

RC::Unreal::UFunction* slider_function(const wchar_t* path, std::size_t bytes) {
    auto* found = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UFunction*>(nullptr, nullptr, path);
    return found && parameter_bytes(found) == bytes ? found : nullptr;
}

// Runs before the widgets on the map get a click. With this byte off the map passes it on.
std::uintptr_t __fastcall hooked_map_mouse_press(std::uintptr_t mapWidget, std::uintptr_t reply,
                                                 std::uintptr_t geometry, std::uintptr_t event) {
    static auto* isHovered = slider_function(L"/Script/UMG.Widget:IsHovered", 1);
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
    auto* brushType = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UStruct*>(
        nullptr, nullptr, STR("/Script/SlateCore.SlateBrush"));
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
    brush[g_layout.brushDrawAs] = std::byte{4}; // ESlateBrushDrawType::RoundedBox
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
    using RC::Unreal::UObjectGlobals::StaticFindObject;
    auto* style = slider->GetValuePtrByPropertyNameInChain<std::byte>(STR("WidgetStyle"));
    auto* styleType = StaticFindObject<RC::Unreal::UStruct*>(nullptr, nullptr, STR("/Script/SlateCore.SliderStyle"));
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

// A button in a box of the slider's panel. It is a tick box that looks like a button, as
// that remembers being clicked. The map works without it, so nothing is lost if it cannot
// be made. Returns the button and its slot.
std::pair<RC::Unreal::UObject*, RC::Unreal::UObject*> add_map_button(
    RC::Unreal::UObject* box, RC::Unreal::UObject* like, const std::vector<std::byte>& font,
    const wchar_t* caption, bool checked) {
    using RC::Unreal::UObjectGlobals::StaticFindObject;
    auto* styleType = StaticFindObject<RC::Unreal::UStruct*>(nullptr, nullptr, STR("/Script/SlateCore.CheckBoxStyle"));
    auto* kind = styleType ? styleType->GetPropertyByNameInChain(STR("CheckBoxType")) : nullptr;
    auto* inside = styleType ? styleType->GetPropertyByNameInChain(STR("Padding")) : nullptr;
    auto* setChecked = slider_function(L"/Script/UMG.CheckBox:SetIsChecked", 1);
    if (!kind || kind->GetSize() != 1 || !inside || inside->GetSize() != sizeof(MarginParam) || !setChecked ||
        !slider_function(L"/Script/UMG.CheckBox:IsChecked", 1)) return {};
    auto* button = create_plate_widget(
        StaticFindObject<RC::Unreal::UClass*>(nullptr, nullptr, STR("/Script/UMG.CheckBox")), box);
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
    style[kind->GetOffset_Internal()] = std::byte{1}; // ESlateCheckBoxType::ToggleButton
    *across = kAlignCentre;
    // Clicking it must not take the keyboard away from the map.
    if (auto* focus = ground_flag(button, STR("IsFocusable"))) focus->SetPropertyValueInContainer(button, false);
    button->ProcessEvent(setChecked, &checked);

    if (!add_text(button, like, font, font_height(font), 1.f, caption)) return {};
    auto* text = child_at(button, 0);
    const auto* colour = text ? text->GetValuePtrByPropertyNameInChain<void>(STR("ColorAndOpacity")) : nullptr;
    SlateColorParam tint{};
    if (!colour || !safe_copy(&tint, colour, sizeof(tint))) return {};
    tint.r = g_lightColor[0]; tint.g = g_lightColor[1]; tint.b = g_lightColor[2]; tint.a = 1.f;
    text->ProcessEvent(g_setColorFn, &tint);
    CanvasAddChildParams child{button, nullptr};
    box->ProcessEvent(g_info.addChild, &child);
    if (!child.result) return {};
    return {button, child.result};
}

void space_above(RC::Unreal::UObject* slot) {
    static auto* setPadding = slider_function(L"/Script/UMG.VerticalBoxSlot:SetPadding", sizeof(MarginParam));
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
    for (std::int32_t i = 0; i < std::min(child_count(widget), 16); ++i)
        if (auto* found = find_plaque(child_at(widget, i), depth + 1)) return found;
    return nullptr;
}

std::wstring hide_caption(int stage);

// "Hide UI" and a picture of its key, H, like the game's Q / E in the legend.
RC::Unreal::UObject* add_hide_button(RC::Unreal::UObject* column, RC::Unreal::UObject* like,
                                     const std::vector<std::byte>& font, RC::Unreal::UObject* keyHint) {
    struct SlotSize { float value; std::uint8_t rule; std::uint8_t pad[3]; };
    auto* row = create_plate_widget(g_info.rowClass, column);
    if (!row) return nullptr;
    const auto [button, slot] = add_map_button(row, like, font, hide_caption(0).c_str(), false);
    if (!button) return nullptr;
    SlotSize fill{1.f, 1, {}};
    std::uint8_t centre = kAlignCentre;
    slot->ProcessEvent(g_info.sizeInRow, &fill);
    slot->ProcessEvent(g_info.centreInRow, &centre);

    auto* original = find_plaque(keyHint);
    auto* originalText = find_text(original, false);
    std::vector<std::byte> look(g_layout.brushSize), keyFont;
    const auto* brush = original ? original->GetValuePtrByPropertyNameInChain<void>(STR("Background")) : nullptr;
    RC::Unreal::UObject* keySlot = nullptr;
    if (brush && originalText && safe_copy(look.data(), brush, look.size()) && copy_text_font(originalText, keyFont)) {
        auto* key = create_plate_widget(g_borderClass, row);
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
        CanvasAddChildParams child{key, nullptr};
        row->ProcessEvent(g_info.addChild, &child);
        keySlot = child.result;
    } else {
        write_status("WARNING: The game's picture of a key was not found; H is shown as text.");
        keySlot = add_text(row, like, font, font_height(font), 1.f, L"H");
    }
    if (!keySlot) return nullptr;
    MarginParam left{8.f, 0.f, 0.f, 0.f};
    keySlot->ProcessEvent(g_info.centreInRow, &centre);
    keySlot->ProcessEvent(g_info.padInRow, &left);
    CanvasAddChildParams add{row, nullptr};
    column->ProcessEvent(g_info.addChild, &add);
    if (!add.result) return nullptr;
    space_above(add.result);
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
    static auto* isChecked = slider_function(L"/Script/UMG.CheckBox:IsChecked", 1);
    static auto* size = slider_function(L"/Script/UMG.CanvasPanelSlot:SetSize", 16);
    if (!g_slider.sun || !isChecked || !size) return;
    if (const bool show = g_mapLook == 2; show != g_slider.sunShown) {
        RC::Unreal::UObject* slot = nullptr;
        if (!read_at(reinterpret_cast<std::uintptr_t>(g_slider.panel.object) + g_layout.widgetSlot, slot) ||
            !slot || !slot->IsA(g_canvasSlotClass)) return;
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

bool create_distance_slider(std::uintptr_t mapWidget) {
    using RC::Unreal::UObjectGlobals::StaticFindObject;
    auto* widget = reinterpret_cast<RC::Unreal::UObject*>(mapWidget);
    const auto part = [&](const wchar_t* name) -> RC::Unreal::UObject* {
        auto* held = widget->GetValuePtrByPropertyNameInChain<RC::Unreal::UObject*>(name);
        return held ? *held : nullptr;
    };
    auto *canvas = part(STR("RootCanvas")), *legend = part(STR("LegendPanel")), *stats = part(STR("LegendStats"));
    if (!canvas || !canvas->IsA(g_panelWidgetClass) || !legend || !legend->IsA(g_borderClass) || !stats) return false;
    auto* like = find_text(stats, false); // there once the legend is filled
    std::vector<std::byte> font;
    const auto* brush = legend->GetValuePtrByPropertyNameInChain<void>(STR("Background"));
    auto* sliderClass = StaticFindObject<RC::Unreal::UClass*>(nullptr, nullptr, STR("/Script/UMG.Slider"));
    auto* setValue = slider_function(L"/Script/UMG.Slider:SetValue", 4);
    auto* setLeast = slider_function(L"/Script/UMG.Slider:SetMinValue", 4);
    auto* anchors = slider_function(L"/Script/UMG.CanvasPanelSlot:SetAnchors", 32);
    auto* alignment = slider_function(L"/Script/UMG.CanvasPanelSlot:SetAlignment", 16);
    auto* size = slider_function(L"/Script/UMG.CanvasPanelSlot:SetSize", 16);
    auto* order = slider_function(L"/Script/UMG.CanvasPanelSlot:SetZOrder", 4);
    if (!like || !copy_text_font(like, font) || !brush || !sliderClass || !setValue || !setLeast || !anchors ||
        !alignment || !size || !order || !g_info.textReady || !g_borderSetContentFn || !g_borderSetBrushFn ||
        !g_borderSetPaddingFn) return false;

    auto* panel = create_plate_widget(g_borderClass, widget);
    auto* column = panel ? create_plate_widget(g_info.columnClass, panel) : nullptr;
    auto* slider = column ? create_plate_widget(sliderClass, column) : nullptr;
    if (!slider) return false;
    std::vector<std::byte> look(g_layout.brushSize);
    if (!safe_copy(look.data(), brush, look.size())) return false;
    panel->ProcessEvent(g_borderSetBrushFn, look.data());
    MarginParam padding{10.f, 6.f, 10.f, 6.f};
    panel->ProcessEvent(g_borderSetPaddingFn, &padding);
    g_slider.value = 1.f;
    const float height = font_height(font);
    if (!add_text(column, like, font, height, 1.f, slider_caption())) return false;
    style_slider(slider);
    // Clicking it must not take the keyboard away from the map.
    if (auto* focus = ground_flag(slider, STR("IsFocusable")))
        focus->SetPropertyValueInContainer(slider, false);
    float least = 0.05f, all = 1.f;
    slider->ProcessEvent(setLeast, &least);
    slider->ProcessEvent(setValue, &all);
    CanvasAddChildParams child{slider, nullptr};
    column->ProcessEvent(g_info.addChild, &child);
    if (!child.result) return false;
    auto* sun = add_sun_button(column, like, font);
    if (!sun) write_status("WARNING: The sun button could not be added to the map.");
    auto* hide = add_hide_button(column, like, font, part(STR("KbmFaceHint")));
    if (!hide) write_status("WARNING: The Hide UI button could not be added to the map.");
    g_slider.sun = sun;
    g_slider.sunShown = true;
    g_slider.hide = hide;
    g_slider.hideText = hide ? child_at(hide, 0) : nullptr;
    g_slider.hideClicked = false;
    if (!set_content_checked(panel, g_borderSetContentFn, column)) return false;

    CanvasAddChildParams add{panel, nullptr};
    canvas->ProcessEvent(g_info.addChild, &add);
    if (!add.result || !add.result->IsA(g_canvasSlotClass)) return false;
    std::array<double, 4> corner{1.0, 0.0, 1.0, 0.0}; // the top right
    Vector2D by{1.0, 0.0}, position{-24.0, 24.0}, area{kSliderPanelWidth, slider_panel_height()};
    std::int32_t above = 5;
    add.result->ProcessEvent(anchors, corner.data());
    add.result->ProcessEvent(alignment, &by);
    add.result->ProcessEvent(g_along.setPosition, &position);
    add.result->ProcessEvent(size, &area);
    add.result->ProcessEvent(order, &above);
    g_slider.map = mapWidget;
    g_slider.panel = ground_object(panel);
    g_slider.slider = slider;
    g_slider.text = child_at(column, 0);
    g_slider.sunText = sun ? child_at(sun, 0) : nullptr;
    g_slider.collapsed = false;
    write_status("SLIDER: added to the map");
    return true;
}

// Every frame while the map is open. True if the limit has to be worked out again.
bool update_distance_slider(std::uintptr_t mapWidget) {
    static auto* getValue = slider_function(L"/Script/UMG.Slider:GetValue", 4);
    static auto* setValue = slider_function(L"/Script/UMG.Slider:SetValue", 4);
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

// Put this mod's rows beside the game's that they go with: how trails are drawn, then
// areas, then waiting times. Only the widgets move; the game's list keeps its order.
void order_legend_rows(std::uintptr_t mapWidget, std::int32_t gameRows, const std::vector<LegendSample>& own) {
    static auto* setPadding = slider_function(L"/Script/UMG.VerticalBoxSlot:SetPadding", sizeof(MarginParam));
    static auto* setAcross = slider_function(L"/Script/UMG.VerticalBoxSlot:SetHorizontalAlignment", 1);
    static auto* setDown = slider_function(L"/Script/UMG.VerticalBoxSlot:SetVerticalAlignment", 1);
    ArrayHeader records{};
    RC::Unreal::UObject* list = nullptr;
    if (map_left_alone() || own.empty() || !setPadding || !setAcross || !setDown || !g_info.addChild ||
        !g_info.legendRows || !read_at(mapWidget + g_info.legendRows, list) || !list ||
        !read_at(mapWidget + kLegendRowCountOffset - 8, records) || !records.data || records.num < gameRows ||
        child_count(list) != gameRows + static_cast<std::int32_t>(own.size())) return;
    std::vector<std::pair<int, RC::Unreal::UObject*>> rows; // place, row
    for (std::int32_t i = 0; i < gameRows; ++i) {
        std::uint8_t kind = 0xFF;
        auto* row = child_at(list, i);
        if (!row || !read_at(records.data + static_cast<std::uintptr_t>(i) * 12 + 8, kind)) return;
        if (kind > kClosedRow) rows.emplace_back(kind == kTerrainParkRow ? 1 : 3, row);
    }
    for (std::size_t i = 0; i < own.size(); ++i) {
        auto* row = child_at(list, gameRows + static_cast<std::int32_t>(i));
        if (!row) return;
        rows.emplace_back(own[i] == LegendSample::Bowl ? 2 : 0, row);
    }
    std::stable_sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [place, row] : rows) {
        RC::Unreal::UObject* slot = nullptr;
        MarginParam padding{};
        std::uint8_t across = 0, down = 0;
        bool known = false;
        if (read_at(reinterpret_cast<std::uintptr_t>(row) + g_layout.widgetSlot, slot) && slot) {
            const auto* oldPadding = slot->GetValuePtrByPropertyNameInChain<MarginParam>(STR("Padding"));
            const auto* oldAcross = slot->GetValuePtrByPropertyNameInChain<std::uint8_t>(STR("HorizontalAlignment"));
            const auto* oldDown = slot->GetValuePtrByPropertyNameInChain<std::uint8_t>(STR("VerticalAlignment"));
            if (oldPadding && oldAcross && oldDown) {
                padding = *oldPadding; across = *oldAcross; down = *oldDown;
                known = true;
            }
        }
        CanvasAddChildParams add{row, nullptr}; // takes it from where it was to the end
        list->ProcessEvent(g_info.addChild, &add);
        if (!add.result || !known) continue;
        add.result->ProcessEvent(setPadding, &padding);
        add.result->ProcessEvent(setAcross, &across);
        add.result->ProcessEvent(setDown, &down);
    }
}

bool clean_view_hides_names() { return g_cleanView.namesFaded; }
bool game_has_focus();

// Whether the mouse is on the slider's panel, or where it would be.
bool mouse_at_corner(std::uintptr_t mapWidget) {
    constexpr double kEdge = 24.0, kAround = 60.0;
    POINT mouse{};
    RECT area{};
    const HWND window = GetForegroundWindow();
    const auto screen = map_viewport(mapWidget);
    if (!screen || !window || !game_has_focus() || !GetCursorPos(&mouse) || !ScreenToClient(window, &mouse) ||
        !GetClientRect(window, &area) || area.right < 1 || area.bottom < 1) return false;
    const double x = screen->right * mouse.x / area.right, y = screen->bottom * mouse.y / area.bottom;
    return x >= screen->right - kEdge - kSliderPanelWidth - kAround && x <= screen->right && y >= 0.0 &&
           y <= kEdge + slider_panel_height() + kAround;
}

// The legend's line with the side the resort is seen from. The keys are beside it.
RC::Unreal::UObject* find_face_text(RC::Unreal::UObject* keyHint, std::wstring& line) {
    auto* widget = keyHint;
    for (int i = 0; widget && i < 3; ++i) {
        RC::Unreal::UObject* parent = nullptr;
        widget->ProcessEvent(g_getParentFn, &parent);
        widget = parent;
        auto* text = find_text(widget, false);
        const auto* value = text ? text->GetValuePtrByPropertyNameInChain<RC::Unreal::FText>(STR("Text")) : nullptr;
        if (!value) continue;
        line = value->ToString();
        if (text != find_text(keyHint, false)) return text;
    }
    return nullptr;
}

// Every frame while the map is open. True if there is more or less room for names.
bool update_clean_view(std::uintptr_t mapWidget) {
    static auto* isChecked = slider_function(L"/Script/UMG.CheckBox:IsChecked", 1);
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

    auto* widget = reinterpret_cast<RC::Unreal::UObject*>(mapWidget);
    const auto part = [&](const wchar_t* name) -> RC::Unreal::UObject* {
        auto* held = widget->GetValuePtrByPropertyNameInChain<RC::Unreal::UObject*>(name);
        return held ? *held : nullptr;
    };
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
    ArrayHeader rows{};
    if (g_resolveWeakObject && read_at(mapWidget + kLegendRowCountOffset - 8, rows) && rows.data &&
        rows.num > 0 && rows.num <= 64 && rows.max >= rows.num) {
        constexpr std::uint64_t kNothing = 0x00000000FFFFFFFFull; // index -1, serial 0
        for (std::int32_t i = 0; i < rows.num; ++i) {
            const auto record = rows.data + static_cast<std::uintptr_t>(i) * 12;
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

// While an easiest way down is lit, a panel below the slider says where it goes, how
// long it is and what its hardest trail is. It is not in the legend, which would jump
// each time as it grows from the bottom of the screen.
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
    auto* widget = reinterpret_cast<RC::Unreal::UObject*>(mapWidget);
    const auto part = [&](const wchar_t* name) -> RC::Unreal::UObject* {
        auto* held = widget->GetValuePtrByPropertyNameInChain<RC::Unreal::UObject*>(name);
        return held ? *held : nullptr;
    };
    auto *canvas = part(STR("RootCanvas")), *legend = part(STR("LegendPanel")), *stats = part(STR("LegendStats"));
    if (!canvas || !canvas->IsA(g_panelWidgetClass) || !legend || !legend->IsA(g_borderClass) || !stats) return false;
    auto* like = find_text(stats, false);
    std::vector<std::byte> font, look(g_layout.brushSize);
    const auto* brush = legend->GetValuePtrByPropertyNameInChain<void>(STR("Background"));
    auto* anchors = slider_function(L"/Script/UMG.CanvasPanelSlot:SetAnchors", 32);
    auto* alignment = slider_function(L"/Script/UMG.CanvasPanelSlot:SetAlignment", 16);
    auto* order = slider_function(L"/Script/UMG.CanvasPanelSlot:SetZOrder", 4);
    auto* leastWidth = slider_function(L"/Script/UMG.TextBlock:SetMinDesiredWidth", 4);
    auto* justify = slider_function(L"/Script/UMG.TextLayoutWidget:SetJustification", 1);
    if (!like || !copy_text_font(like, font) || !brush || !safe_copy(look.data(), brush, look.size()) || !anchors ||
        !alignment || !order || !g_canvasSlotSetAutoSizeFn || !g_info.textReady || !g_borderSetContentFn ||
        !g_borderSetBrushFn || !g_borderSetPaddingFn) return false;
    auto* panel = create_plate_widget(g_borderClass, widget);
    auto* column = panel ? create_plate_widget(g_info.columnClass, panel) : nullptr;
    if (!column) return false;
    panel->ProcessEvent(g_borderSetBrushFn, look.data());
    MarginParam padding{10.f, 6.f, 10.f, 6.f};
    panel->ProcessEvent(g_borderSetPaddingFn, &padding);
    std::array<RC::Unreal::UObject*, 3> texts{};
    for (std::int32_t i = 0; i < 3; ++i) {
        const bool title = i == 0;
        if (!add_text(column, like, font, font_height(font), title ? 0.75f : 1.f, title ? L"Easiest way down" : L"") ||
            !(texts[static_cast<std::size_t>(i)] = child_at(column, i))) return false;
        // The panel grows to the left: on the right the texts stay where they are.
        std::uint8_t right = 2; // ETextJustify::Right
        if (justify) texts[static_cast<std::size_t>(i)]->ProcessEvent(justify, &right);
    }
    float width = kWayPanelText;
    if (leastWidth) texts[0]->ProcessEvent(leastWidth, &width);
    if (!set_content_checked(panel, g_borderSetContentFn, column)) return false;
    set_widget_visibility(panel, kCollapsed);
    CanvasAddChildParams add{panel, nullptr};
    canvas->ProcessEvent(g_info.addChild, &add);
    if (!add.result || !add.result->IsA(g_canvasSlotClass)) return false;
    std::array<double, 4> corner{1.0, 0.0, 1.0, 0.0}; // the top right
    Vector2D by{1.0, 0.0};
    std::int32_t above = 5;
    std::uint8_t fits = 1;
    add.result->ProcessEvent(anchors, corner.data());
    add.result->ProcessEvent(alignment, &by);
    add.result->ProcessEvent(g_canvasSlotSetAutoSizeFn, &fits);
    add.result->ProcessEvent(order, &above);
    g_wayPanel = {mapWidget, ground_object(panel), texts};
    write_status("WAY DOWN panel: added to the map");
    return true;
}

// A difficulty by the game's own name for it, which its legend has.
std::wstring difficulty_name(std::uintptr_t mapWidget, int level) {
    ArrayHeader rows{};
    RC::Unreal::UObject* list = nullptr;
    if (g_info.legendRows && read_at(mapWidget + kLegendRowCountOffset - 8, rows) && rows.data && rows.num > 0 &&
        rows.num <= 64 && rows.max >= rows.num && read_at(mapWidget + g_info.legendRows, list) && list &&
        child_count(list) >= rows.num)
        for (std::int32_t i = 0; i < rows.num; ++i) {
            // 12-byte records: weak pointer to the row, kind (0 = difficulty), difficulty.
            const auto record = rows.data + static_cast<std::uintptr_t>(i) * 12;
            std::uint8_t kind = 0xFF, difficulty = 0xFF;
            if (!read_at(record + 8, kind) || !read_at(record + 9, difficulty) || kind != 0 ||
                difficulty != level) continue;
            auto* row = child_at(list, i);
            auto* text = child_count(row) >= 2 ? find_text(child_at(row, 1), false) : nullptr;
            const auto* value = text
                ? text->GetValuePtrByPropertyNameInChain<RC::Unreal::FText>(STR("Text")) : nullptr;
            if (const auto name = value ? value->ToString() : std::wstring{}; !name.empty()) return name;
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
    static auto* leastWidth = slider_function(L"/Script/UMG.TextBlock:SetMinDesiredWidth", 4);
    if (leastWidth && g_along.prepass && g_along.getDesiredSize) {
        float width = kWayPanelText;
        g_wayPanel.texts[0]->ProcessEvent(leastWidth, &width);
        for (std::size_t i = 0; i < g_wayDown.ends.size(); ++i) {
            write(i);
            for (auto* text : g_wayPanel.texts) {
                Vector2D size{};
                text->ProcessEvent(g_along.prepass, nullptr);
                text->ProcessEvent(g_along.getDesiredSize, &size);
                if (size.x < 1000.0) width = std::max(width, static_cast<float>(std::ceil(size.x)));
            }
        }
        g_wayPanel.texts[0]->ProcessEvent(leastWidth, &width);
    }
    write(g_wayDown.choice);
    RC::Unreal::UObject* slot = nullptr;
    if (read_at(reinterpret_cast<std::uintptr_t>(g_wayPanel.panel.object) + g_layout.widgetSlot, slot) && slot) {
        const bool slider = distance_slider_panel(mapWidget) && !g_slider.collapsed;
        Vector2D position{-24.0, 24.0 + (slider ? slider_panel_height() + 8.0 : 0.0)};
        slot->ProcessEvent(g_along.setPosition, &position);
    }
    set_widget_visibility(g_wayPanel.panel.object, kHitTestInvisible);
    g_wayPanel.start = g_wayDown.start;
    g_wayPanel.goal = g_wayDown.goal;
}

// Work the limit out for the slider and the side the resort is seen from.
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

// Finds where lines on the map are in the resort, and so how much of them to show.
class LimitedLines {
public:
    explicit LimitedLines(const MapCamera& camera) : m_camera(camera) {}

    // For each point of a line: 0 = shown, up to kLimitSteps = past the limit.
    std::vector<std::uint8_t> steps(std::int32_t index, const std::vector<Vector2D>& points) {
        const auto& line = known(index);
        std::vector<std::uint8_t> result(points.size(), line.crosses ? 0 : line.all);
        if (line.crosses)
            for (std::size_t p = 0; p < points.size(); ++p) {
                double best = std::numeric_limits<double>::infinity();
                for (const auto& [at, step] : line.places) {
                    const double x = at.x - points[p].x, y = at.y - points[p].y, d = x * x + y * y;
                    if (d < best) { best = d; result[p] = step; }
                }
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
                const int parts = std::clamp(static_cast<int>(std::hypot(b.x - a.x, b.y - a.y) / kLongest) + 1, 1, 300);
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
        std::uint8_t all = 0; // if it does not cross the limit
        std::vector<std::pair<Vector2D, std::uint8_t>> places;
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
            if (m_camera.depth(p) > 1.0) line.places.emplace_back(m_camera.project(p), step);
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
        for (const auto& [at, near_] : places) {
            const double d = std::hypot(at.x - peak.x, at.y - peak.y);
            if (d < best) { best = d; shown = near_; }
        }
        if (shown) g_shownPeaks.push_back(peak);
    }
    g_peaksInstalled = peaks.num;
}

// Put the labels back where the game had them, as it does itself when the camera
// moves, before working out again which ones to hide or to move.
void put_back_labels(std::uintptr_t mapWidget) {
    constexpr std::uintptr_t kInViewOffset = 0x60;
    ArrayHeader records{};
    std::vector<PlacedLabel> placed;
    if (mapWidget != g_checkedMapWidget || !read_placed_labels(mapWidget, placed) ||
        !read_at(mapWidget + kMapPlacedLabelsOffset, records) ||
        records.num != static_cast<std::int32_t>(placed.size())) return;
    std::unordered_map<std::uint64_t, RC::Unreal::UObject*> known;
    for (const auto& label : g_checkedLabels) known[label.handle] = label.widget;
    for (std::size_t i = 0; i < placed.size(); ++i) {
        const auto found = known.find(placed[i].handle);
        std::uint8_t inView = 0;
        RC::Unreal::UObject* slot = nullptr;
        if (found == known.end() ||
            !read_at(records.data + static_cast<std::uintptr_t>(i) * 104 + kInViewOffset, inView)) continue;
        set_widget_visibility(found->second, inView ? kHitTestInvisible : kHidden);
        if (!inView || !read_at(reinterpret_cast<std::uintptr_t>(found->second) + g_layout.widgetSlot, slot) ||
            !slot || !slot->IsA(g_canvasSlotClass)) continue;
        Vector2D corner{placed[i].box.left, placed[i].box.top};
        slot->ProcessEvent(g_along.setPosition, &corner);
    }
}

// Runs whenever the game has projected its lines, so also while the camera moves.
void update_line_facing(std::uintptr_t mapWidget) {
    constexpr double kShortest = 60.0; // on screen: a shorter stretch joins the one beside it
    g_lineFacing.clear();
    g_lineFacingLayer = 0;
    g_limitedBowlPaths.clear();
    g_shownPeaks.clear();
    g_peaksInstalled = -1;
    std::uintptr_t layer = 0;
    ArrayHeader strokes{};
    const auto camera = map_camera(mapWidget);
    if (!camera) {
        g_farLimit.on = false;
        return;
    }
    update_far_limit(*camera);
    if ((g_coveredLines != 1 && !g_farLimit.on) || g_trailGround.empty() ||
        !read_at(mapWidget + kMapStrokeLayerOffset, layer) || !layer ||
        !read_at(layer + 0x328, strokes) || !strokes.data || strokes.num < 1 ||
        strokes.num > 16384 || strokes.max < strokes.num) {
        g_farLimit.on = false;
        return;
    }
    LimitedLines limited(*camera);
    if (g_farLimit.on) {
        for (auto path : g_hiddenBowlPaths) {
            if (g_coveredLines != 1) path.visible.assign(path.points.size(), 1);
            const auto limits = limited.steps(path.index, path.points);
            for (std::size_t k = 0; k < limits.size(); ++k)
                if (limits[k] * 2 >= kLimitSteps) path.visible[k] = 0;
            g_limitedBowlPaths.push_back(std::move(path));
        }
        limit_peaks(layer, *camera);
    }
    struct Seen { Vector2D at; double away; };
    std::unordered_map<std::int32_t, std::vector<Seen>> trails;
    int faded = 0;
    std::string names;
    g_lineFacing.resize(static_cast<std::size_t>(strokes.num));
    for (std::int32_t i = 0; i < strokes.num; ++i) {
        StrokePath path;
        if (!read_stroke_path(strokes.data + static_cast<std::uintptr_t>(i) * 72, path)) continue;
        const std::size_t count = path.points.size();
        std::vector<std::uint8_t> steps(count, 0);
        const auto ground = g_trailGround.find(path.index);
        const auto face = [&] {
            const auto [entry, added] = trails.try_emplace(path.index);
            auto& seen = entry->second;
            if (added) {
                const auto& line = ground->second.line;
                std::vector<double> away;
                for (const auto& point : line) away.push_back(turned_away(point, camera->origin));
                for (std::size_t k = 0; k < line.size(); ++k) {
                    if (!(camera->depth(line[k].place) > 1.0)) continue;
                    // The average of about 150 m, so that small bumps do not matter.
                    const std::size_t from = k >= 3 ? k - 3 : 0, to = std::min(k + 3, line.size() - 1);
                    double sum = 0.0;
                    for (std::size_t n = from; n <= to; ++n) sum += away[n];
                    seen.push_back({camera->project(line[k].place), sum / static_cast<double>(to - from + 1)});
                }
            }
            if (seen.empty()) return;
            for (std::size_t p = 0; p < count; ++p) {
                double best = std::numeric_limits<double>::infinity(), away = 0.0;
                for (const auto& point : seen) {
                    const double x = point.at.x - path.points[p].x, y = point.at.y - path.points[p].y;
                    const double d = x * x + y * y;
                    if (d < best) { best = d; away = point.away; }
                }
                steps[p] = static_cast<std::uint8_t>(std::lround(away * kFacingSteps));
            }
            // Stretch by stretch: one that is too short takes the step before it.
            for (std::size_t from = 0; from + 1 < count;) {
                std::size_t to = from + 1;
                double length = 0.0;
                for (;; ++to) {
                    length += std::hypot(path.points[to].x - path.points[to - 1].x,
                                         path.points[to].y - path.points[to - 1].y);
                    if (to + 1 >= count || steps[to] != steps[from]) break;
                }
                if (length < kShortest) {
                    const auto step = from > 0 ? steps[from - 1] : steps[to];
                    for (std::size_t p = from; p < to; ++p) steps[p] = step;
                }
                from = to;
            }
            if (count > 1) steps[count - 1] = steps[count - 2];
        };
        if (g_coveredLines == 1 && ground != g_trailGround.end()) face();
        LineFacing line{path.index, path.points, path.visible, std::vector<std::uint8_t>(count, 0), steps};
        if (g_farLimit.on) limited.apply(line);
        if (std::all_of(line.steps.begin(), line.steps.end(), [](auto v) { return v == 0; })) continue;
        ++faded;
        names += " " + std::to_string(path.index) + ":" +
                 std::to_string(*std::max_element(line.steps.begin(), line.steps.end()));
        g_lineFacing[static_cast<std::size_t>(i)] = std::move(line);
    }
    g_lineFacingLayer = layer;
    if (g_facingLogs.fetch_add(1) % 200 == 0 && g_facingLogs < 4000)
        write_status("FACING: lines=" + std::to_string(strokes.num) + " faded=" + std::to_string(faded) +
                     " (index:step)" + names);
}

// The furthest trail or lift in front of the camera.
double furthest_resort_point(const MapCamera& camera) {
    double furthest = 0.0;
    for (const auto& p : g_resortPoints)
        if (camera.depth(p) > 1.0)
            furthest = std::max(furthest, std::hypot(p.x - camera.origin.x, p.y - camera.origin.y,
                                                     p.z - camera.origin.z));
    return furthest;
}

// --- Hubs on summits ------------------------------------------------------------
// The game centres a hub's label on the hub. On a summit or a ridge every line
// runs down from there, so a label without a sign is clearer just above it. On a
// slope, or where only trails pass, lines come from above as well: the label stays.
struct HubGround { Vector3D centre{}; bool summit = false; };
std::map<Guid, HubGround> g_hubGrounds; // by the hub's ID

// On a summit or ridge the ground around is lower in most directions; on a
// slope it is lower in about half of them.
bool stands_on_summit(RC::Unreal::UObject* context, const Vector3D& centre, const std::string& name) {
    constexpr int kDirections = 16;
    constexpr double kDistances[] = {10000.0, 15000.0, 20000.0, 30000.0, 40000.0};
    constexpr double kLevel = 0.03;       // a gentler slope than this counts as level
    constexpr double kMostlyLower = 0.66; // share of the ground around that has to be lower
    const double here = ground_height(context, centre.x, centre.y);
    if (here == 0.0) return false;
    double lower = 0.0, known = 0.0;
    std::string profile;
    for (const double distance : kDistances) {
        profile += " | " + std::to_string(static_cast<int>(distance / 100.0)) + "m:";
        for (int i = 0; i < kDirections; ++i) {
            const double angle = i * 2.0 * 3.14159265358979323846 / kDirections;
            const double height = ground_height(context, centre.x + distance * std::cos(angle),
                                                centre.y + distance * std::sin(angle));
            if (height == 0.0) { profile += " -"; continue; } // no terrain there
            const double rise = height - here;
            known += 1.0;
            lower += rise < -kLevel * distance ? 1.0 : rise <= kLevel * distance ? 0.5 : 0.0;
            profile += " " + std::to_string(static_cast<int>(std::lround(rise / 100.0)));
        }
    }
    const double share = known > 0.0 ? lower / known : 0.0;
    const bool summit = share >= kMostlyLower;
    write_status("SUMMIT " + std::string(summit ? "yes " : "no  ") + name + " lower=" +
                 std::to_string(static_cast<int>(std::lround(share * 100.0))) + "%" + profile);
    return summit;
}

// Runs right after the game has placed the labels. It keeps each label's box and
// its distance from the hub, and uses those when the camera moves and to find the
// name under the mouse, so change them along with the widget.
void raise_summit_labels(std::uintptr_t mapWidget, std::uintptr_t sourceContext) {
    constexpr std::uintptr_t kBoxOffset = 0x08, kDistanceOffset = 0x50;
    constexpr double kClearance = 5.0; // above the hub: room for the station's symbol
    g_raisedSummits.clear();
    g_yieldingHubs.clear();
    ArrayHeader areas{}, records{}, items{};
    std::vector<PlacedLabel> placed;
    RC::Unreal::UObject* canvas = nullptr;
    if (map_left_alone() || !g_facilitiesKnown || !g_along.ready || !g_ground.terrain ||
        !g_ground.height || !mapWidget || !sourceContext ||
        !read_at(sourceContext + kAreaRecordsOffset, areas) || !areas.data || areas.num < 1 ||
        areas.num > 1024 || areas.max < areas.num ||
        !read_at(sourceContext + 0x70, items) || !items.data || items.num < 1 ||
        items.num > kMaxSourceRecords || items.max < items.num || !read_placed_labels(mapWidget, placed) ||
        !read_at(mapWidget + kMapPlacedLabelsOffset, records) ||
        records.num != static_cast<std::int32_t>(placed.size()) ||
        !read_at(mapWidget + kMapLabelCanvasOffset, canvas) || !canvas ||
        !canvas->IsA(g_panelWidgetClass)) return;
    auto* context = reinterpret_cast<RC::Unreal::UObject*>(mapWidget);
    const auto children = canvas_children(canvas);
    const auto viewport = map_viewport(mapWidget);
    const auto is_lift = [&](std::int32_t index) {
        std::uint8_t shape = 0xFF;
        return index >= 0 && index < items.num &&
               read_at(items.data + static_cast<std::uintptr_t>(index) * kSourceRecordBytes, shape) && shape == 1;
    };
    std::vector<Vector3D> stations; // both ends of every lift
    for (std::int32_t i = 0; i < items.num; ++i) {
        ArrayHeader points{};
        Vector3D first{}, last{};
        if (!is_lift(i) ||
            !read_at(items.data + static_cast<std::uintptr_t>(i) * kSourceRecordBytes + 24, points) ||
            !points.data || points.num < 2 || points.num > 16384 || !read_at(points.data, first) ||
            !read_at(points.data + static_cast<std::uintptr_t>(points.num - 1) * sizeof(Vector3D), last)) continue;
        stations.push_back(first);
        stations.push_back(last);
    }
    const auto has_station = [&](std::uintptr_t area) {
        constexpr double kMargin = 2000.0; // 20 m around the hub's box
        Vector3D low{}, high{};
        return read_at(area + kAreaBoxOffset, low) &&
               read_at(area + kAreaBoxOffset + sizeof(Vector3D), high) &&
               std::any_of(stations.begin(), stations.end(), [&](const Vector3D& p) {
                   return p.x >= low.x - kMargin && p.x <= high.x + kMargin &&
                          p.y >= low.y - kMargin && p.y <= high.y + kMargin; });
    };
    // Moves a label and what the game keeps about its place.
    const auto shift = [&](std::size_t i, double x, double y) {
        auto& item = placed[i];
        const auto record = records.data + static_cast<std::uintptr_t>(i) * 104;
        Vector2D distance{}; // from the place it belongs to, to its top left corner
        RC::Unreal::UObject* slot = nullptr;
        const auto child = children.find(static_cast<std::uint32_t>(item.handle));
        if (child == children.end() || !read_at(record + kDistanceOffset, distance) ||
            !read_at(reinterpret_cast<std::uintptr_t>(child->second) + g_layout.widgetSlot, slot) ||
            !slot || !slot->IsA(g_canvasSlotClass)) return false;
        item.box = {item.box.left + x, item.box.top + y, item.box.right + x, item.box.bottom + y};
        distance = {distance.x + x, distance.y + y};
        safe_copy(reinterpret_cast<void*>(record + kBoxOffset), &item.box, sizeof(item.box));
        safe_copy(reinterpret_cast<void*>(record + kDistanceOffset), &distance, sizeof(distance));
        Vector2D corner{item.box.left, item.box.top};
        slot->ProcessEvent(g_along.setPosition, &corner);
        return true;
    };
    const auto overlap = [](const LabelBox& a, const LabelBox& b) {
        if (b.right - b.left < 1.0 || b.bottom - b.top < 1.0) return false; // a hidden altitude
        return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
    };
    std::string raised, kept;
    struct Summit { std::size_t label; std::string name; };
    std::vector<Summit> summits;
    for (std::size_t i = 0; i < placed.size(); ++i) {
        auto& item = placed[i];
        if (item.category != kAreaLabel || item.index < 0 || item.index >= areas.num) continue;
        const auto area = areas.data + static_cast<std::uintptr_t>(item.index) * kAreaRecordBytes;
        Guid id{};
        if (!read_at(area, id)) continue;
        std::string name;
        for (const wchar_t c : ftext_to_label_name(reinterpret_cast<const RC::Unreal::FText*>(area + 0x78)))
            name.push_back(c < 128 ? static_cast<char>(c) : '?');
        auto& ground = g_hubGrounds[id];
        if (ground.centre.x != item.anchor.x || ground.centre.y != item.anchor.y)
            ground = {item.anchor, stands_on_summit(context, item.anchor, name)};
        if (has_ticket_office(area)) continue;
        if (ground.summit && has_station(area)) {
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
        const auto record = records.data + static_cast<std::uintptr_t>(i) * 104;
        Vector2D distance{}; // from the hub to the label's top left corner
        const double width = item.box.right - item.box.left, height = item.box.bottom - item.box.top;
        if (!read_at(record + kDistanceOffset, distance) || !(width > 1.0) || !(height > 1.0) ||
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
                if (n == i || other.category != kAreaLabel || !overlap(at, other.box) ||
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
            if (placed[n].category != kLineLabel || !overlap(box, other)) continue;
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
                if (length >= best || overlap(there, box)) continue;
                bool free = true;
                for (std::size_t k = 0; k < placed.size() && free; ++k)
                    free = k == n || k == i || !overlap(there, placed[k].box);
                for (const auto& earlier : moves) {
                    const auto& from = placed[earlier.label].box;
                    free = free && !overlap(there, {from.left + earlier.x, from.top + earlier.y,
                                                    from.right + earlier.x, from.bottom + earlier.y});
                }
                if (free) { best = length; move = {n, way.x, way.y}; }
            }
            if (best < kFurthest) moves.push_back(move);
        }
        const double across = box.left - item.box.left, down = box.top - item.box.top;
        if (!shift(i, across, down)) continue;
        g_raisedSummits.insert(item.handle);
        for (const auto& move : moves) shift(move.label, move.x, move.y);
        raised += " [" + name + " " + std::to_string(static_cast<int>(across)) + "," +
                  std::to_string(static_cast<int>(down)) + "]";
    }
    static std::atomic<unsigned int> reports{0};
    if (reports.fetch_add(1) < 150) write_status("SUMMIT raised:" + raised + (kept.empty() ? "" : " left:" + kept));
}

// A bowl's area as a sheet of squares that follows the terrain and stays above
// it. All lengths are centimetres.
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

template <typename T>
ArrayHeader array_header(const std::vector<T>& values) {
    ArrayHeader header{};
    header.data = reinterpret_cast<std::uintptr_t>(values.data());
    header.num = header.max = static_cast<std::int32_t>(values.size());
    return header;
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
    const float day = kOpacity[std::clamp(g_mapLook.load(), 0, 2)][style];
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
bool draw_ground_bowl(GroundBowl& bowl) {
    const bool hatched = g_strokeStyle == StrokeStyle::Hatched;
    bowl.view = g_groundView.version;
    bowl.opacity = ground_opacity();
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

// Called for every frame in which the Resort Map is open.
void update_ground_shading(std::uintptr_t mapWidget) {
    using RC::Unreal::UObjectGlobals::StaticFindObject;
    if (!g_ground.ready) return;
    g_ground.idleTicks = 0;
    if (!shades_bowls(g_strokeStyle) || g_bowlRings.empty()) {
        remove_ground_shading("nothing to shade");
        return;
    }
    std::uint64_t shape = 14695981039346656037ULL;
    const auto mix = [&](std::int64_t value) {
        shape = (shape ^ static_cast<std::uint64_t>(value)) * 1099511628211ULL;
    };
    mix(static_cast<std::int64_t>(g_strokeStyle.load()));
    for (const auto& ring : g_bowlRings) {
        mix(ring.index);
        for (const auto& p : ring.points) {
            mix(static_cast<std::int64_t>(p.x));
            mix(static_cast<std::int64_t>(p.y));
        }
    }
    if (!g_ground.active || shape != g_ground.shape) {
        remove_ground_shading("outlines or style changed");
        g_ground.shape = shape;
        g_ground.active = true;
        g_ground.frames = g_ground.cuts = 0;
        g_ground.milliseconds = g_ground.longest = 0.0;
        g_ground.next = 0;
        for (const auto& ring : g_bowlRings) {
            g_ground.bowls.emplace_back();
            g_ground.bowls.back().index = ring.index;
        }
    }
    auto* source = StaticFindObject<RC::Unreal::UObject*>(nullptr, nullptr, kGroundRibbon);
    if (!source) {
        write_status("WARNING: Ground material is not loaded; shading is painted instead.");
        remove_ground_shading("no material");
        g_ground.ready = g_groundShading = false;
        return;
    }
    if (!g_ground.changedMaterial.object) {
        auto* flag = ground_flag(source, STR("bDisableDepthTest"));
        if (flag && flag->GetPropertyValueInContainer(source)) {
            g_ground.changedMaterial = ground_object(source);
            flag->SetPropertyValueInContainer(source, false);
        }
    }

    std::uintptr_t layer = 0;
    const auto highlighted = read_at(mapWidget + kMapStrokeLayerOffset, layer) && layer
        ? highlighted_trails(layer) : std::nullopt;
    const auto fixed = static_cast<std::size_t>(g_areaColour.load());
    const bool hatched = g_strokeStyle == StrokeStyle::Hatched;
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
                            bowl.opacity != ground_opacity() || bowl.limit != g_farLimit.version ||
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
            if (draw_ground_bowl(bowl) && !bowl.material) {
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

// Called for every engine frame; the map stops updating when it is closed.
void ground_engine_tick() {
    if (g_slider.idleTicks < 1000) ++g_slider.idleTicks;
    if (g_ground.idleTicks < 1000) ++g_ground.idleTicks;
    if (g_ground.idleTicks == 11) remove_ground_shading("map closed");
}

void resolve_ground_functions() {
    using RC::Unreal::UObjectGlobals::StaticFindObject;
    const auto find = [](const wchar_t* path, std::size_t bytes) -> RC::Unreal::UFunction* {
        auto* fn = StaticFindObject<RC::Unreal::UFunction*>(nullptr, nullptr, path);
        const std::size_t found = fn ? parameter_bytes(fn) : 0;
        if (fn && found == bytes) return fn;
        write_status("GROUND lookup failed, parameter bytes=" + std::to_string(found) +
                     " expected=" + std::to_string(bytes));
        return nullptr;
    };
    g_ground.spawn = find(L"/Script/Engine.GameplayStatics:BeginDeferredActorSpawnFromClass", 0x90);
    g_ground.finish = find(L"/Script/Engine.GameplayStatics:FinishSpawningActor", 0x80);
    g_ground.section = find(L"/Script/ProceduralMeshComponent.ProceduralMeshComponent:CreateMeshSection_LinearColor", 0x9A);
    g_ground.material = find(L"/Script/Engine.PrimitiveComponent:CreateDynamicMaterialInstance", 0x20);
    g_ground.color = find(L"/Script/Engine.MaterialInstanceDynamic:SetVectorParameterValue", 0x18);
    g_ground.height = find(L"/Script/SkiResortSimulator.TerrainUtils:GetHeightAtLocation", 0x1C);
    g_ground.destroy = find(L"/Script/Engine.Actor:K2_DestroyActor", 0);
    g_ground.statics = StaticFindObject<RC::Unreal::UObject*>(
        nullptr, nullptr, STR("/Script/Engine.Default__GameplayStatics"));
    g_ground.terrain = StaticFindObject<RC::Unreal::UObject*>(
        nullptr, nullptr, STR("/Script/SkiResortSimulator.Default__TerrainUtils"));
    g_ground.actorClass = StaticFindObject<RC::Unreal::UClass*>(
        nullptr, nullptr, STR("/Script/SkiResortSimulator.TrailHighlightBandActor"));
    auto* mesh = g_ground.actorClass
        ? g_ground.actorClass->GetPropertyByNameInChain(STR("MeshComponent")) : nullptr;
    if (mesh && mesh->GetSize() == 8)
        g_ground.meshOffset = static_cast<std::size_t>(mesh->GetOffset_Internal());
    g_ground.ready = g_ground.spawn && g_ground.finish && g_ground.section && g_ground.material &&
        g_ground.color && g_ground.height && g_ground.destroy && g_ground.statics &&
        g_ground.terrain && g_ground.meshOffset;
    if (g_ground.ready) {
        RC::Unreal::Hook::RegisterEngineTickPostCallback(
            [](auto&, RC::Unreal::UEngine*, float, bool) { ground_engine_tick(); },
            {false, true, STR("ResortMapViewTweaks"), STR("GroundShading")});
    }
    write_status(std::string("Ground shading: ") + (g_ground.ready ? "ready" : "unavailable"));
}

// --- Map look ------------------------------------------------------------------
// The map is the live world seen by the player's camera, which can carry colour
// grading of its own. While the map is open it does, on top of the game's own
// grading; every setting is put back when the map closes. The camera's blend
// weight and materials are left alone: tilt-shift and the colour-vision filter
// use those.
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
    float level = 0.f; // 0 = the game's look, 1 = all of ours
    RC::Unreal::UFunction* getNight = nullptr;
    RC::Unreal::UClass* timeClass = nullptr;
    float night = 0.f;  // on the map, by the game's own measure: 0 by day, 1 at night
    int nightTicks = 0; // until it is asked again
} g_look;

float look_night() { return g_look.held.object ? g_look.night : 0.f; }
float look_strength() { return g_look.held.object ? g_look.level : 0.f; }

// --- Clear sky -----------------------------------------------------------------
// A printed piste map is always drawn on a sunny day, so the Painted look lights
// the map as at 10 am under a clear sky, or 2 pm with the button on the map. Only the
// picture changes: the game's own lighting and weather-effect updates are given a clear
// day to work from,
// and the real time and weather are put back before they return.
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
// Past the edge of the resort's terrain the world is empty: tilted up, the map
// showed a dark blue band below the horizon. With the Painted look the game's
// height fog becomes a haze the colour of a pale sky. It begins near the edge of
// the terrain, but never before the last trail or lift, as those are drawn over it.
// It soon hides everything beyond, and it thins with height, so the sky above stays
// the game's own blue.
struct SkyHaze {
    bool ready = false;
    std::size_t fog = 0, component = 0; // offsets: controller.HeightFog, fog actor.Component
    std::size_t brightest = 0, darkest = 0; // offsets: the controller's daytime exposure range
    std::size_t density = 0, falloff = 0, start = 0, opacity = 0, cutoff = 0, colour = 0;
    RC::Unreal::UFunction *setDensity = nullptr, *setFalloff = nullptr, *setStart = nullptr,
                          *setOpacity = nullptr, *setCutoff = nullptr, *setColour = nullptr,
                          *getLocation = nullptr;
    GroundObject held;                       // the fog being changed
    std::array<float, 5> original{};         // density, falloff, start, opacity, cutoff
    std::array<float, 4> originalColour{};
    double fogHeight = 0.0;                  // where the fog's density is measured from
    double white = 0.0;                      // the brightness that shows as white
    // Worked out from the map camera, and eased towards.
    double edge = 0.0;
    std::array<float, 5> wanted{};           // as original
    std::array<float, 4> wantedColour{};
    bool applying = false;
    int countdown = 0, logs = 0;
} g_haze;

RC::Unreal::UObject* haze_fog(RC::Unreal::UObject** found = nullptr) {
    auto* controller = RC::Unreal::UObjectGlobals::FindFirstOf(STR("ClayEnvironmentController"));
    if (found) *found = controller;
    std::uintptr_t actor = 0;
    RC::Unreal::UObject* component = nullptr;
    if (!controller || !read_at(reinterpret_cast<std::uintptr_t>(controller) + g_haze.fog, actor) || !actor ||
        !read_at(actor + g_haze.component, component)) return nullptr;
    return component;
}

void haze_set(RC::Unreal::UObject* fog, RC::Unreal::UFunction* setter, std::size_t field, float value) {
    float now = 0.f;
    if (read_at(reinterpret_cast<std::uintptr_t>(fog) + field, now) &&
        std::abs(now - value) <= std::abs(value) * 1e-4f) return;
    fog->ProcessEvent(setter, &value);
}

void haze_set_colour(RC::Unreal::UObject* fog, std::array<float, 4> colour) {
    std::array<float, 4> now{};
    if (read_at(reinterpret_cast<std::uintptr_t>(fog) + g_haze.colour, now) && now == colour) return;
    fog->ProcessEvent(g_haze.setColour, colour.data());
}

void apply_haze() {
    if (!g_haze.applying || !g_haze.held.object || !ground_object_alive(g_haze.held)) return;
    auto* fog = g_haze.held.object;
    haze_set(fog, g_haze.setStart, g_haze.start, g_haze.wanted[2]);
    haze_set(fog, g_haze.setFalloff, g_haze.falloff, g_haze.wanted[1]);
    haze_set(fog, g_haze.setDensity, g_haze.density, g_haze.wanted[0]);
    haze_set(fog, g_haze.setOpacity, g_haze.opacity, g_haze.wanted[3]);
    haze_set(fog, g_haze.setCutoff, g_haze.cutoff, g_haze.wanted[4]);
    haze_set_colour(fog, g_haze.wantedColour);
}

void release_haze() {
    g_haze.applying = false;
    g_paintedSky.on = false;
    if (!g_haze.held.object) return;
    if (ground_object_alive(g_haze.held)) {
        auto* fog = g_haze.held.object;
        haze_set(fog, g_haze.setDensity, g_haze.density, g_haze.original[0]);
        haze_set(fog, g_haze.setFalloff, g_haze.falloff, g_haze.original[1]);
        haze_set(fog, g_haze.setStart, g_haze.start, g_haze.original[2]);
        haze_set(fog, g_haze.setOpacity, g_haze.opacity, g_haze.original[3]);
        haze_set(fog, g_haze.setCutoff, g_haze.cutoff, g_haze.original[4]);
        haze_set_colour(fog, g_haze.originalColour);
    }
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

// The skyline: for each strip of the view, the highest point of the terrain on
// screen. The sky is painted above it, so it never covers the terrain.
void update_painted_sky(std::uintptr_t mapWidget, const MapCamera& camera) {
    auto& sky = g_paintedSky;
    const auto view = map_viewport(mapWidget);
    if (!view || !read_at(mapWidget + kMapStrokeLayerOffset, sky.layer) || !sky.layer) {
        sky.on = false;
        return;
    }
    const std::array<double, 8> key{camera.origin.x, camera.origin.y, camera.origin.z, camera.forward.x,
                                    camera.forward.y, camera.forward.z, camera.scale.y, view->right};
    if (sky.on && key == sky.key) return;
    sky.key = key;

    constexpr double kDegrees = 180.0 / 3.14159265358979323846;
    constexpr int kStrips = 240, kRaysPerStrip = 1;
    const auto started = std::chrono::steady_clock::now();
    const double width = view->right - view->left;
    const double pitch = std::asin(std::clamp(camera.forward.z, -1.0, 1.0));
    const double horizon = camera.centre.y + camera.scale.y * std::tan(pitch);
    // Down to the terrain, even below the horizon: past the terrain's edge is
    // nothing but haze, which the sky covers.
    std::vector<double> skyline(kStrips, view->bottom + 1.0);
    auto* context = reinterpret_cast<RC::Unreal::UObject*>(mapWidget);
    // Level rays fanning out from the camera. Seen from above, a level line
    // leans across the view, so the fan reaches past both sides of the screen:
    // otherwise the strips at the edges would find no terrain at all.
    constexpr int kRays = kStrips * kRaysPerStrip * 3 / 2;
    const double fanLeft = view->left - width * 0.25;
    for (int ray = 0; ray < kRays; ++ray) {
        const double across = (fanLeft + (ray + 0.5) * width * 1.5 / kRays - camera.centre.x) / camera.scale.x;
        double dx = camera.forward.x + camera.right.x * across, dy = camera.forward.y + camera.right.y * across;
        const double length = std::hypot(dx, dy);
        if (length < 1e-9) continue;
        dx /= length;
        dy /= length;
        const auto mark = [&](double at, double height) { // returns how high on screen
            const Vector3D top{camera.origin.x + dx * at, camera.origin.y + dy * at, height};
            if (camera.depth(top) < 100.0) return std::numeric_limits<double>::infinity();
            const auto screen = camera.project(top);
            const int strip = static_cast<int>(std::floor((screen.x - view->left) / width * kStrips));
            if (strip >= 0 && strip < kStrips) skyline[strip] = std::min(skyline[strip], screen.y);
            return screen.y;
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
                // The steps are long this far away and the quick heights stop a square
                // short, which gave the edge teeth. Close in on where it really ends.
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
    // A strip that no ray happened to reach takes the higher skyline of its
    // nearest neighbours that did, so the sky does not cover the terrain there.
    {
        const auto found = skyline;
        for (int strip = 0; strip < kStrips; ++strip) {
            if (found[strip] <= view->bottom) continue;
            double best = view->bottom + 1.0;
            for (int step = 1; step <= 4; ++step) {
                double nearby = view->bottom + 1.0;
                if (strip - step >= 0 && found[strip - step] <= view->bottom) nearby = found[strip - step];
                if (strip + step < kStrips && found[strip + step] <= view->bottom)
                    nearby = nearby > view->bottom ? found[strip + step] : std::min(nearby, found[strip + step]);
                if (nearby <= view->bottom) { best = nearby; break; }
            }
            skyline[strip] = best;
        }
    }
    // Corners between strips take the higher of the two, so the sky stays above both.
    sky.pale = {};
    sky.deep = {};
    constexpr int kRows = 10;
    std::vector<std::uint32_t> previous;
    for (int edge = 0; edge <= kStrips; ++edge) {
        const double x = view->left + edge * width / kStrips;
        const double line = std::min(skyline[std::max(edge - 1, 0)], skyline[std::min(edge, kStrips - 1)]) - 0.5;
        const double bottom = std::clamp(line, view->top, view->bottom);
        std::vector<std::uint32_t> column;
        for (int row = 0; row <= kRows; ++row) {
            const double y = view->top + (bottom - view->top) * row / kRows;
            // How high above the horizon this point of the sky is.
            const double elevation = pitch * kDegrees + std::atan((camera.centre.y - y) / camera.scale.y) * kDegrees;
            const float deep = static_cast<float>(std::pow(std::clamp((elevation - 2.0) / 28.0, 0.0, 1.0), 0.8));
            column.push_back(sky.pale.add({x, y}, 1.f));
            sky.deep.add({x, y}, deep);
        }
        if (!previous.empty())
            for (int row = 0; row < kRows; ++row) {
                const auto a = previous[row], b = previous[row + 1], c = column[row], d = column[row + 1];
                sky.pale.triangle(a, b, c);
                sky.pale.triangle(b, d, c);
            }
        previous = std::move(column);
    }
    sky.deep.indices = sky.pale.indices;
    sky.on = true;
    if (sky.logs < 8) {
        ++sky.logs;
        const auto highest = *std::min_element(skyline.begin(), skyline.end());
        std::ostringstream log;
        log << "SKY painted: horizon at " << horizon << ", skyline from " << highest << " to "
            << *std::max_element(skyline.begin(), skyline.end()) << ", view " << view->right << "x" << view->bottom
            << ", " << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count()
            << " ms";
        write_status(log.str());
    }
}

// Every frame of the Painted look.
void update_haze(std::uintptr_t mapWidget, float deltaSeconds) {
    if (!g_haze.ready) return;
    RC::Unreal::UObject* controller = nullptr;
    auto* fog = haze_fog(&controller);
    if (!fog) return release_haze();
    if (g_haze.held.object != fog || !ground_object_alive(g_haze.held)) {
        g_haze.held = ground_object(fog);
        const auto base = reinterpret_cast<std::uintptr_t>(fog);
        const std::array<std::size_t, 5> fields{g_haze.density, g_haze.falloff, g_haze.start, g_haze.opacity,
                                                g_haze.cutoff};
        for (std::size_t i = 0; i < fields.size(); ++i) read_at(base + fields[i], g_haze.original[i]);
        read_at(base + g_haze.colour, g_haze.originalColour);
        Vector3D at{};
        fog->ProcessEvent(g_haze.getLocation, &at);
        g_haze.fogHeight = at.z;
        // The game's fog has no colour of its own, so the haze's brightness comes
        // from the camera's exposure: what shows as white on a clear day.
        float low = 0.f, high = 0.f;
        read_at(reinterpret_cast<std::uintptr_t>(controller) + g_haze.darkest, low);
        read_at(reinterpret_cast<std::uintptr_t>(controller) + g_haze.brightest, high);
        const double ev = std::clamp(static_cast<double>(high > low ? (low + high) / 2.f : high), -4.0, 20.0);
        g_haze.white = 1.2 * std::exp2(ev);
        std::ostringstream log;
        log << "HAZE: game fog density=" << g_haze.original[0] << " falloff=" << g_haze.original[1]
            << " start=" << g_haze.original[2] << " opacity=" << g_haze.original[3]
            << " cutoff=" << g_haze.original[4] << " colour=" << g_haze.originalColour[0] << ","
            << g_haze.originalColour[1] << "," << g_haze.originalColour[2] << " height=" << at.z
            << " exposure EV100 " << low << " to " << high;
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

    // Thick enough that the light through 30% of the way to the edge beyond the
    // start is an eighth, halving in density every 600 m higher up.
    constexpr double kHalving = 60000.0; // cm
    const double start = std::max(g_haze.edge * 0.85, furthest_resort_point(*camera) * 1.03);
    const double perCm = 3.0 / (g_haze.edge * 0.30) * look_strength();
    const double falloff = 1.0 / kHalving;
    const double power = std::clamp(falloff * (camera->origin.z - g_haze.fogHeight), -100.0, 100.0);
    const double density = 1000.0 * perCm * std::exp2(power);
    // The light blue that the printed maps fade distant mountains into: #8CBFE3.
    // At the exposure's own white it came out almost white, so it is a little darker.
    const auto white = static_cast<float>(g_haze.white) * 0.75f;
    g_haze.wantedColour = {0.262f * white, 0.521f * white, 0.768f * white, 1.f};
    g_haze.wanted = {static_cast<float>(std::min(density, 1e30)), static_cast<float>(falloff * 1000.0),
                     static_cast<float>(start), 1.f, 0.f};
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
    using RC::Unreal::UObjectGlobals::StaticFindObject;
    const auto offset = [](const wchar_t* owner, const wchar_t* name, int size, std::size_t& out) {
        auto* type = StaticFindObject<RC::Unreal::UStruct*>(nullptr, nullptr, owner);
        auto* property = type ? type->GetPropertyByNameInChain(name) : nullptr;
        if (!property || property->GetSize() != size) return false;
        out = static_cast<std::size_t>(property->GetOffset_Internal());
        return true;
    };
    const auto function = [](const wchar_t* name, std::size_t size) -> RC::Unreal::UFunction* {
        auto* found = StaticFindObject<RC::Unreal::UFunction*>(nullptr, nullptr, name);
        return found && parameter_bytes(found) == size ? found : nullptr;
    };
    constexpr auto kFog = L"/Script/Engine.ExponentialHeightFogComponent";
    g_haze.setDensity = function(L"/Script/Engine.ExponentialHeightFogComponent:SetFogDensity", 4);
    g_haze.setFalloff = function(L"/Script/Engine.ExponentialHeightFogComponent:SetFogHeightFalloff", 4);
    g_haze.setStart = function(L"/Script/Engine.ExponentialHeightFogComponent:SetStartDistance", 4);
    g_haze.setOpacity = function(L"/Script/Engine.ExponentialHeightFogComponent:SetFogMaxOpacity", 4);
    g_haze.setCutoff = function(L"/Script/Engine.ExponentialHeightFogComponent:SetFogCutoffDistance", 4);
    g_haze.setColour = function(L"/Script/Engine.ExponentialHeightFogComponent:SetFogInscatteringColor", 16);
    g_haze.getLocation = function(L"/Script/Engine.SceneComponent:K2_GetComponentLocation", 24);
    g_haze.ready =
        offset(L"/Script/SkiResortSimulator.ClayEnvironmentController", L"HeightFog", 8, g_haze.fog) &&
        offset(L"/Script/Engine.ExponentialHeightFog", L"Component", 8, g_haze.component) &&
        offset(L"/Script/SkiResortSimulator.ClayEnvironmentController", L"AutoExposureMinEV100", 4, g_haze.darkest) &&
        offset(L"/Script/SkiResortSimulator.ClayEnvironmentController", L"AutoExposureMaxEV100", 4, g_haze.brightest) &&
        offset(kFog, L"FogDensity", 4, g_haze.density) && offset(kFog, L"FogHeightFalloff", 4, g_haze.falloff) &&
        offset(kFog, L"StartDistance", 4, g_haze.start) && offset(kFog, L"FogMaxOpacity", 4, g_haze.opacity) &&
        offset(kFog, L"FogCutoffDistance", 4, g_haze.cutoff) &&
        offset(kFog, L"FogInscatteringLuminance", 16, g_haze.colour) &&
        g_haze.setDensity && g_haze.setFalloff && g_haze.setStart && g_haze.setOpacity && g_haze.setCutoff &&
        g_haze.setColour && g_haze.getLocation && g_world.projectionReady;
    return g_haze.ready;
}

// Holds a value of the game's for as long as it is in scope.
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
    // Going from night to day would otherwise dazzle until the exposure catches up.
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
    // Without moods the light is plain. Otherwise a storm that ended after 11 am
    // would seem to have only just passed, and tint the map yellow all evening.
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

RC::Unreal::UObject* look_subsystem(std::uintptr_t mapWidget, RC::Unreal::UClass* type) {
    WorldSubsystemParams params{reinterpret_cast<RC::Unreal::UObject*>(mapWidget), type, nullptr};
    if (type) g_world.subsystemLibrary->ProcessEvent(g_world.getSubsystem, &params);
    return params.result;
}

// Where the hour to show today is in the month. False if the sums do not agree with the game's clock.
bool find_clear_phase(std::uintptr_t mapWidget) {
    auto* time = look_subsystem(mapWidget, g_look.timeClass);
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
    auto* effects = look_subsystem(mapWidget, g_sky.effectsClass);
    if (!effects) return;
    for (std::size_t i = 0; i < g_sky.effects.size(); ++i) {
        const bool actor = i >= 2;
        RC::Unreal::UObject* object = nullptr;
        if (!read_at(reinterpret_cast<std::uintptr_t>(effects) + g_sky.effects[i], object) || !object) continue;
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
    using RC::Unreal::UObjectGlobals::StaticFindObject;
    const auto offset = [](const wchar_t* owner, const wchar_t* name, int size, std::size_t& out) {
        auto* type = StaticFindObject<RC::Unreal::UStruct*>(nullptr, nullptr, owner);
        auto* property = type ? type->GetPropertyByNameInChain(name) : nullptr;
        if (!property || property->GetSize() != size) {
            std::string plain;
            for (const auto* c = name; *c; ++c) plain += static_cast<char>(*c);
            write_status("SKY: " + plain + " not found");
            return false;
        }
        out = static_cast<std::size_t>(property->GetOffset_Internal());
        return true;
    };
    const auto flag = [](const wchar_t* owner, const wchar_t* name) -> RC::Unreal::FBoolProperty* {
        auto* type = StaticFindObject<RC::Unreal::UStruct*>(nullptr, nullptr, owner);
        auto* property = type ? type->GetPropertyByNameInChain(name) : nullptr;
        return property ? RC::Unreal::CastField<RC::Unreal::FBoolProperty>(property) : nullptr;
    };
    const auto function = [](const wchar_t* name, std::size_t size) -> RC::Unreal::UFunction* {
        auto* found = StaticFindObject<RC::Unreal::UFunction*>(nullptr, nullptr, name);
        return found && parameter_bytes(found) == size ? found : nullptr;
    };
    constexpr auto kController = L"/Script/SkiResortSimulator.ClayEnvironmentController";
    constexpr auto kTime = L"/Script/SkiResortSimulator.TimeSubsystem";
    constexpr auto kWeather = L"/Script/SkiResortSimulator.WeatherSubsystem";
    constexpr auto kEffects = L"/Script/SkiResortSimulator.WeatherEffectsSubsystem";
    std::size_t gameTime = 0, phase = 0, timeline = 0, temperature = 0;
    const bool offsets = offset(kController, L"CachedTimeSubsystem", 8, g_sky.time) &&
        offset(kController, L"CachedWeatherSubsystem", 8, g_sky.weather) &&
        offset(kController, L"AutoExposureSpeedUp", 4, g_sky.eyeSpeeds[0]) &&
        offset(kController, L"AutoExposureSpeedDown", 4, g_sky.eyeSpeeds[1]) &&
        offset(kController, L"AutoExposureSpeedUp_Night", 4, g_sky.eyeSpeeds[2]) &&
        offset(kController, L"AutoExposureSpeedDown_Night", 4, g_sky.eyeSpeeds[3]) &&
        offset(kTime, L"GameTime", 12, gameTime) &&
        offset(L"/Script/SkiResortSimulator.SimTime", L"MonthPhase", 4, phase) &&
        offset(kWeather, L"ForecastTimeline", 16, timeline) &&
        offset(kWeather, L"CurrentBaseTemperature", 4, temperature) &&
        offset(kEffects, L"SnowFarVFXComponent", 8, g_sky.effects[0]) &&
        offset(kEffects, L"RainFarVFXComponent", 8, g_sky.effects[1]) &&
        offset(kEffects, L"SnowDetailActor", 8, g_sky.effects[2]) &&
        offset(kEffects, L"RainDetailActor", 8, g_sky.effects[3]);
    g_sky.monthPhase = gameTime + phase;
    g_sky.getDays = function(L"/Script/SkiResortSimulator.TimeSubsystem:GetEffectiveDaysThisMonth", 4);
    g_sky.getHour = function(L"/Script/SkiResortSimulator.TimeSubsystem:GetTimeOfDayHours", 4);
    g_sky.setVisible = function(L"/Script/Engine.SceneComponent:SetVisibility", 2);
    g_sky.setHidden = function(L"/Script/Engine.Actor:SetActorHiddenInGame", 1);
    g_sky.visible = flag(L"/Script/Engine.SceneComponent", L"bVisible");
    g_sky.hidden = flag(L"/Script/Engine.Actor", L"bHidden");
    g_sky.effectsClass = StaticFindObject<RC::Unreal::UClass*>(nullptr, nullptr, kEffects);
    return offsets && timeline == kWeatherTimeline && temperature == 0x88 && g_look.ready &&
           g_look.getNight && g_sky.getDays && g_sky.getHour && g_sky.setVisible &&
           g_sky.setHidden && g_sky.visible && g_sky.hidden && g_sky.effectsClass;
}

// Steps of a twentieth: the hatching is redrawn whenever this changes.
float read_night(std::uintptr_t mapWidget) {
    if (!g_look.getNight || g_sky.on) return 0.f; // a clear sky is always by day
    auto* time = look_subsystem(mapWidget, g_look.timeClass);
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

// Our value of a setting at the current strength. Colours work on top of the game's.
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
    auto* pawnClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
        nullptr, nullptr, STR("/Script/SkiResortSimulator.SkiResortCameraPawn"));
    if (!player || !pawnClass ||
        !read_at(reinterpret_cast<std::uintptr_t>(player) + g_look.pawn, pawn) || !pawn ||
        !pawn->IsA(pawnClass) ||
        !read_at(reinterpret_cast<std::uintptr_t>(pawn) + g_look.camera, camera) || !camera) return false;

    // The game's grading comes from the volume that its weather sets up.
    std::uintptr_t volume = 0;
    if (auto* weather = RC::Unreal::UObjectGlobals::FindFirstOf(STR("ClayEnvironmentController"))) {
        auto* held = weather->GetPropertyByNameInChain(STR("PostProcessVolume"));
        RC::Unreal::UObject* actor = nullptr;
        if (held && held->GetSize() == 8 &&
            read_at(reinterpret_cast<std::uintptr_t>(weather) + held->GetOffset_Internal(), actor) && actor)
            if (auto* settings = actor->GetPropertyByNameInChain(STR("Settings")))
                volume = reinterpret_cast<std::uintptr_t>(actor) + settings->GetOffset_Internal();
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

// Every frame while the map is open.
// --- Map tilt --------------------------------------------------------------------
// The map lets the camera pan and zoom but keeps the angle of the view it flew to.
// Here the mouse tilts it. The camera keeps its own pitch, yaw and roll, which it turns
// to in every frame, but they are not in the reflection data: they are found by
// matching the camera's current angle, and only used once a small test tilt has
// moved the view. Each view starts at the game's angle.
std::string hex(std::size_t value) {
    std::ostringstream text;
    text << "0x" << std::hex << value;
    return text.str();
}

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
    read_at(mapWidget + 0x5E0, face);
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
    if (address != g_tilt.pawn) {
        const auto logs = g_tilt.logs;
        const auto keep = std::make_pair(g_tilt.getPawn, g_tilt.pawnClass);
        g_tilt = {};
        std::tie(g_tilt.getPawn, g_tilt.pawnClass) = keep;
        g_tilt.ready = true;
        g_tilt.logs = logs;
        g_tilt.pawn = address;
        g_tilt.face = face;
    }
    const auto write_pitch = [&](double pitch) {
        return safe_copy(reinterpret_cast<void*>(address + g_tilt.field), &pitch, sizeof(pitch));
    };

    if (!g_tilt.field) {
        if (input == 0.0 || std::abs(view.x) < 1.0) return;
        constexpr std::size_t kFrom = 0x300, kTo = 0xC00;
        int matches = 0;
        for (std::size_t at = kFrom; at + sizeof(Rotation) <= kTo; at += 8) {
            Rotation r{};
            if (g_tilt.rejected.count(at) || !read_at(address + at, r) ||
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
    const auto function = [](const wchar_t* path) {
        return UObjectGlobals::StaticFindObject<UFunction*>(nullptr, nullptr, path); };
    auto* library = UObjectGlobals::StaticFindObject<UObject*>(
        nullptr, nullptr, STR("/Script/Engine.Default__KismetMaterialLibrary"));
    auto* values = UObjectGlobals::StaticFindObject<UObject*>(
        nullptr, nullptr, STR("/Game/Materials/MPC_TerrainSurface.MPC_TerrainSurface"));
    auto* get = function(STR("/Script/Engine.KismetMaterialLibrary:GetScalarParameterValue"));
    auto* set = function(STR("/Script/Engine.KismetMaterialLibrary:SetScalarParameterValue"));
    struct Params { UObject *context, *collection; FName name; float value; };
    static_assert(offsetof(Params, value) == 24);
    if (!library || !values || !get || !set || parameter_bytes(get) != 28 || parameter_bytes(set) != 28) {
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
    auto* redraw = function(STR("/Script/Engine.RuntimeVirtualTextureComponent:Invalidate"));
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
    using RC::Unreal::UObjectGlobals::StaticFindObject;
    auto* settings = StaticFindObject<RC::Unreal::UStruct*>(
        nullptr, nullptr, STR("/Script/Engine.PostProcessSettings"));
    const auto offset = [](const wchar_t* owner, const wchar_t* name, std::size_t size, std::size_t& out) {
        auto* type = StaticFindObject<RC::Unreal::UStruct*>(nullptr, nullptr, owner);
        auto* property = type ? type->GetPropertyByNameInChain(name) : nullptr;
        if (!property || static_cast<std::size_t>(property->GetSize()) != size) return false;
        out = static_cast<std::size_t>(property->GetOffset_Internal());
        return true;
    };
    int found = 0;
    if (settings) {
        for (int i = 0; i < kLookFields; ++i) {
            auto& field = g_look.fields[static_cast<std::size_t>(i)];
            auto* value = settings->GetPropertyByNameInChain(kLookNames[i]);
            auto* flag = RC::Unreal::CastField<RC::Unreal::FBoolProperty>(
                settings->GetPropertyByNameInChain((std::wstring(L"bOverride_") + kLookNames[i]).c_str()));
            if (!value || !flag || static_cast<std::size_t>(value->GetSize()) != look_bytes(i)) {
                write_status("LOOK: setting " + std::to_string(i) + " not found");
                continue;
            }
            field.offset = static_cast<std::size_t>(value->GetOffset_Internal());
            field.flag = flag;
            ++found;
        }
    }
    g_look.ready = g_look.fields[kLookGain].flag && g_world.getOwningPlayer && g_world.projectionReady &&
        offset(L"/Script/Engine.CameraComponent", L"PostProcessSettings",
               static_cast<std::size_t>(settings->GetStructureSize()), g_look.settings) &&
        offset(L"/Script/Engine.Controller", L"Pawn", 8, g_look.pawn) &&
        offset(L"/Script/SkiResortSimulator.SkiResortCameraPawn", L"FollowCamera", 8, g_look.camera);
    g_look.timeClass = StaticFindObject<RC::Unreal::UClass*>(
        nullptr, nullptr, STR("/Script/SkiResortSimulator.TimeSubsystem"));
    auto* getNight = StaticFindObject<RC::Unreal::UFunction*>(
        nullptr, nullptr, STR("/Script/SkiResortSimulator.TimeSubsystem:GetAmbientNightWeight"));
    if (getNight && parameter_bytes(getNight) == sizeof(float) && g_world.getSubsystem &&
        parameter_bytes(g_world.getSubsystem) == sizeof(WorldSubsystemParams) && g_world.subsystemLibrary)
        g_look.getNight = getNight;
    else
        write_status("WARNING: The map look cannot tell night from day.");
    if (g_look.ready)
        RC::Unreal::Hook::RegisterEngineTickPostCallback(
            [](auto&, RC::Unreal::UEngine*, float deltaSeconds, bool) { look_engine_tick(deltaSeconds); },
            {false, true, STR("ResortMapViewTweaks"), STR("MapLook")});
    write_status(std::string("Map look: ") + (g_look.ready ? "ready" : "unavailable") +
                 ", settings=" + std::to_string(found) + "/" + std::to_string(int{kLookFields}));
}

} // namespace

// --- Four map views ------------------------------------------------------------
// The game makes up to three views of a resort ("faces"), only from the sides its
// runs look towards, and its keys stop at either end of the list. Here the sides
// without a view get one as well, using the game's own functions to place the
// camera and to measure what it sees, and the keys go round all four.
struct MapFace {
    float azimuth = 0.f; // degrees; 90 is titled North, 180 East, 270 South, 0 West
    Vector3D position{};
    double pitch = 0.0, yaw = 0.0, roll = 0.0;
    float fieldOfView = 0.f;
    ArrayHeader items{}, areas{}; // indices of the names that show
};
static_assert(sizeof(MapFace) == 96 && offsetof(MapFace, position) == 8 &&
              offsetof(MapFace, pitch) == 0x20 && offsetof(MapFace, fieldOfView) == 0x38 &&
              offsetof(MapFace, items) == 0x40 && offsetof(MapFace, areas) == 0x50);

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
                                        NativeView* areas, std::uintptr_t params,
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

bool add_missing_views(std::uintptr_t content, std::uintptr_t params,
                       const NativeFunctionRef* height, ArrayHeader* faces) {
    constexpr float kEnough = 0.4f; // the game's own share of a line that has to be in view
    ArrayHeader items{}, areas{};
    if (faces->num < 1 || faces->num > kSides || !faces->data || !read_at(content, items) ||
        !read_at(content + 0x10, areas) || items.num < 0 || items.num > kMaxSourceRecords ||
        areas.num < 0 || areas.num > 1024 || (items.num && !items.data) ||
        (areas.num && !areas.data)) return false;
    const auto itemCount = static_cast<std::size_t>(items.num);
    const auto areaCount = static_cast<std::size_t>(areas.num);

    struct View {
        MapFace face;
        int slot = -1; // where the game put it, or -1 for a new one
        std::vector<std::int32_t> items, areas;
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
        const auto listedAreas = read_face_list(face.areas, areas.num);
        if (!std::isfinite(face.azimuth) || !listedItems || !listedAreas) return false;
        auto& view = views[static_cast<std::size_t>(side_of(face.azimuth))];
        if (view.slot < 0) {
            view.slot = slot;
            view.face = face;
        } else {
            spare.push_back(slot); // two views of one side: keep the first, with all names
        }
        for (const auto& [from, to] : {std::pair{&*listedItems, &view.items},
                                       std::pair{&*listedAreas, &view.areas}})
            for (const auto index : *from)
                if (std::find(to->begin(), to->end(), index) == to->end()) to->push_back(index);
    }

    std::vector<std::int32_t> allItems(itemCount), allAreas(areaCount);
    std::iota(allItems.begin(), allItems.end(), 0);
    std::iota(allAreas.begin(), allAreas.end(), 0);

    // The camera of a new view looks straight from its side and takes in the whole
    // resort. The functions may change what they are given, so each gets a copy.
    {
        NativeArray points;
        auto heightRef = *height;
        NativeView itemView{allItems.data(), items.num}, areaView{allAreas.data(), areas.num};
        g_views.framePoints(content, &itemView, &areaView, params, &heightRef, &points);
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
            constexpr double kDegrees = 180.0 / 3.14159265358979323846;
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
        // The game had to name everything on one of its own views, even what hardly
        // shows there. If a new view shows it, that is where its name belongs.
        for (auto& view : views)
            if (view.slot >= 0)
                std::erase_if(view.items, [&](std::int32_t i) {
                    return !enough(view, i) && std::any_of(views.begin(), views.end(),
                        [&](const View& other) { return other.slot < 0 && enough(other, i); });
                });
    }

    // As in the game, a hub is named where one of its lifts is. One without lifts
    // is named on every new view.
    struct Id {
        std::uint64_t low, high;
        bool operator==(const Id& other) const { return low == other.low && high == other.high; }
    };
    std::vector<std::optional<Id>> lifts(itemCount);
    for (std::size_t i = 0; i < itemCount; ++i) {
        const auto record = items.data + i * kSourceRecordBytes;
        std::uint8_t shape = 0xFF;
        Id id{};
        if (read_at(record, shape) && shape == 1 && read_at(record + 8, id)) lifts[i] = id;
    }
    for (std::int32_t area = 0; area < areas.num; ++area) {
        ArrayHeader ids{};
        if (!read_at(areas.data + static_cast<std::uintptr_t>(area) * kAreaRecordBytes + 0x48, ids) ||
            ids.num < 0 || ids.num > 256 || (ids.num && !ids.data)) return false;
        std::vector<Id> own(static_cast<std::size_t>(ids.num));
        if (ids.num && !safe_copy(own.data(), reinterpret_cast<const void*>(ids.data),
                                  own.size() * sizeof(Id))) return false;
        const auto has_lift = [&](std::int32_t i) {
            const auto& lift = lifts[static_cast<std::size_t>(i)];
            return lift && std::find(own.begin(), own.end(), *lift) != own.end();
        };
        const bool anyLift = std::any_of(allItems.begin(), allItems.end(), has_lift);
        for (auto& view : views)
            if (view.slot < 0 && (!anyLift || std::any_of(view.items.begin(), view.items.end(), has_lift)))
                view.areas.push_back(area);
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
        view.face.areas = memory.areas;
        set_native_list(view.face.items, view.items);
        set_native_list(view.face.areas, view.areas);
        result[static_cast<std::size_t>(i)] = view.face;
        std::ostringstream text;
        text << std::fixed << std::setprecision(0) << " " << kSideNames[side]
             << (isNew ? "(new" : "(game") << " azimuth=" << view.face.azimuth
             << " yaw=" << view.face.yaw << " pitch=" << view.face.pitch
             << " height=" << view.face.position.z / 100.0 << "m lines=" << view.items.size()
             << " hubs=" << view.areas.size() << ")";
        report += text.str();
    }
    std::memcpy(reinterpret_cast<void*>(faces->data), result.data(), sizeof(result));
    write_status("VIEWS of " + std::to_string(items.num) + " lines and " +
                 std::to_string(areas.num) + " hubs:" + report);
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
    if (!map_left_alone() && read_at(mapWidget + 0x5E0, current) && read_at(mapWidget + 0x5DC, count))
        step = step_round(current, count, step);
    g_originalNextFace(mapWidget, step);
}

// The same keys after leaving the map for the resort: the game calls this in every
// frame that the key is down, so only the first one counts.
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

// The function called at `address`, which has to be a direct call.
std::uintptr_t called_function(std::uintptr_t address) {
    std::array<std::uint8_t, 5> code{};
    if (!read_at(address, code) || code[0] != 0xE8) return 0;
    std::int32_t distance = 0;
    std::memcpy(&distance, code.data() + 1, sizeof(distance));
    const auto target = address + code.size() + static_cast<std::intptr_t>(distance);
    return is_executable_address(reinterpret_cast<const void*>(target)) ? target : 0;
}

class ResortMapViewTweaks final : public RC::CppUserModBase {
public:
    ResortMapViewTweaks() : RC::CppUserModBase() {
        ModName = STR("ResortMapViewTweaks");
        ModVersion = STR("1.8.0");
        ModDescription = STR("Configurable bowl centrelines, bowl labels and trail-name placement");
        ModAuthors = STR("Resort Map View Tweaks project");
        // Do not touch logs here: INI settings are loaded in on_unreal_init().
        // Logging is strictly opt-in via debug=true in the mod-root INI.
    }

    void on_unreal_init() override {
        if (m_hooked) return;
        load_mod_settings();
        // Establish the initial INI state; subsequent map opens only re-read
        // when the file timestamp or size has changed.
        {
            std::lock_guard<std::mutex> lock(g_visualReloadMutex);
            g_visualIniStampValid = current_ini_stamp(g_visualIniTimestamp,
                                                      g_visualIniBytes);
        }
        // Resolve all five native entrypoints before modifying any game code.
        const bool mapFunctionsResolved = resolve_native_functions(g_nativeFunctions);
        // Independent of the map hooks: only patches widget data on request.
        resolve_spinner_style_helper();
        if (!mapFunctionsResolved) return;
        const std::uintptr_t address = g_nativeFunctions.generator;
        MH_STATUS status = MH_Initialize();
        if (status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) {
            write_status("ERROR: MH_Initialize failed: " + std::to_string(status));
            return;
        }
        m_minhookReady = true;
        g_hookAddress = reinterpret_cast<void*>(address);
        status = MH_CreateHook(g_hookAddress,
                               reinterpret_cast<void*>(&hooked_generator),
                               reinterpret_cast<void**>(&g_original));
        if (status != MH_OK) {
            write_status("ERROR: MH_CreateHook failed: " + std::to_string(status));
            return;
        }
        m_hookCreated = true;
        status = MH_EnableHook(g_hookAddress);
        if (status != MH_OK) {
            write_status("ERROR: MH_EnableHook failed: " + std::to_string(status));
            return;
        }
        m_hooked = true;
        write_status("Map geometry hook enabled.");
        { // All line modes are available after an in-game Apply.
            g_paintLineAddress = reinterpret_cast<void*>(g_nativeFunctions.paintLine);
            if (!is_executable_address(g_paintLineAddress)) {
                write_status("WARNING: Map paint-line function invalid; bowl lines may remain solid.");
            } else {
                status = MH_CreateHook(g_paintLineAddress,
                            reinterpret_cast<void*>(&hooked_paint_line),
                            reinterpret_cast<void**>(&g_originalPaintLine));
                if (status != MH_OK) {
                    write_status("WARNING: Paint-line hook create failed (" +
                                 std::to_string(status) + "); bowl lines may remain solid.");
                } else {
                    m_paintHookCreated = true;
                    status = MH_EnableHook(g_paintLineAddress);
                    if (status == MH_OK) {
                        m_paintHooked = true;
                        write_status(std::string("Bowl paint-line hook enabled: ") + line_style_name(g_strokeStyle));
                    } else {
                        write_status("WARNING: Paint-line hook enable failed (" +
                                     std::to_string(status) + "); bowl lines may remain solid.");
                    }
                }
            }
        }
        { // All three text modes explicitly style bowl labels.
            g_textBlockClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
                nullptr, nullptr, STR("/Script/UMG.TextBlock"));
            g_panelWidgetClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
                nullptr, nullptr, STR("/Script/UMG.PanelWidget"));
            g_userWidgetClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
                nullptr, nullptr, STR("/Script/UMG.UserWidget"));
            g_richTextBlockClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
                nullptr, nullptr, STR("/Script/UMG.RichTextBlock"));
            { // Prepare box-label UMG functions for later style changes.
                g_canvasPanelClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
                    nullptr, nullptr, STR("/Script/UMG.CanvasPanel"));
                g_canvasSlotClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
                    nullptr, nullptr, STR("/Script/UMG.CanvasPanelSlot"));
                g_borderClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
                    nullptr, nullptr, STR("/Script/UMG.Border"));
                g_contentWidgetClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
                    nullptr, nullptr, STR("/Script/UMG.ContentWidget"));
                const auto func = [](const wchar_t* name) {
                    return RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UFunction*>(
                        nullptr, nullptr, name);
                };
                g_getParentFn = func(L"/Script/UMG.Widget:GetParent");
                g_canvasAddChildFn = func(L"/Script/UMG.CanvasPanel:AddChildToCanvas");
                g_borderSetContentFn = func(L"/Script/UMG.ContentWidget:SetContent");
                g_borderSetBrushFn = func(L"/Script/UMG.Border:SetBrush");
                g_borderSetPaddingFn = func(L"/Script/UMG.Border:SetPadding");
                g_contentSetContentFn = func(L"/Script/UMG.ContentWidget:SetContent");
                g_panelRemoveChildFn = func(L"/Script/UMG.PanelWidget:RemoveChild");
                g_canvasSlotSetLayoutFn = func(L"/Script/UMG.CanvasPanelSlot:SetLayout");
                g_canvasSlotSetAutoSizeFn = func(L"/Script/UMG.CanvasPanelSlot:SetAutoSize");
                g_canvasSlotSetZOrderFn = func(L"/Script/UMG.CanvasPanelSlot:SetZOrder");
                write_status("Boxed-label reflection: Canvas=" +
                    std::to_string(g_canvasPanelClass != nullptr) +
                    " Slot=" + std::to_string(g_canvasSlotClass != nullptr) +
                    " Border=" + std::to_string(g_borderClass != nullptr) +
                    " SetBrush=" + std::to_string(g_borderSetBrushFn != nullptr) +
                    " AddChild=" + std::to_string(g_canvasAddChildFn != nullptr) +
                    " ContentWidget=" + std::to_string(g_contentWidgetClass != nullptr) +
                    " ContentSet=" + std::to_string(g_contentSetContentFn != nullptr) +
                    " PanelRemove=" + std::to_string(g_panelRemoveChildFn != nullptr));
            }
            g_setFontFn = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UFunction*>(
                nullptr, nullptr, STR("/Script/UMG.TextBlock:SetFont"));
            g_setColorFn = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UFunction*>(
                nullptr, nullptr, STR("/Script/UMG.TextBlock:SetColorAndOpacity"));
            g_getChildrenCountFn = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UFunction*>(
                nullptr, nullptr, STR("/Script/UMG.PanelWidget:GetChildrenCount"));
            g_getChildAtFn = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UFunction*>(
                nullptr, nullptr, STR("/Script/UMG.PanelWidget:GetChildAt"));
            resolve_engine_layout();
            if (!g_textBlockClass || !g_panelWidgetClass || !g_setFontFn ||
                !g_setColorFn || !g_getChildrenCountFn || !g_getChildAtFn) {
                write_status("WARNING: Required UMG reflection not found; label text may remain default.");
                write_status("  TextBlock=" + std::to_string(g_textBlockClass != nullptr) +
                             " PanelWidget=" + std::to_string(g_panelWidgetClass != nullptr) +
                             " SetFont=" + std::to_string(g_setFontFn != nullptr) +
                             " SetColor=" + std::to_string(g_setColorFn != nullptr) +
                             " Count=" + std::to_string(g_getChildrenCountFn != nullptr) +
                             " GetChildAt=" + std::to_string(g_getChildAtFn != nullptr));
            }
        }
        // Needed for hidden-mode marker suppression EVEN when text=default.
        // This function runs after the label builder has consumed the original
        // projected data, so it is safe to blank bowl stroke points here.
        { // Required for label placement and the Hidden mode at any time.
            g_installMapStrokesAddress = reinterpret_cast<void*>(g_nativeFunctions.installMapStrokes);
            if (!is_executable_address(g_installMapStrokesAddress)) {
                write_status("WARNING: Map stroke installer not executable; hidden markers may remain visible.");
            } else {
                status = MH_CreateHook(g_installMapStrokesAddress,
                    reinterpret_cast<void*>(&hooked_install_map_strokes),
                    reinterpret_cast<void**>(&g_originalInstallMapStrokes));
                if (status != MH_OK) {
                    write_status("WARNING: Map stroke installer hook creation failed: " + std::to_string(status));
                } else {
                    m_labelHookCreated = true;
                    status = MH_EnableHook(g_installMapStrokesAddress);
                    if (status == MH_OK) {
                        m_labelHooked = true;
                        write_status("Post-label map stroke installation hook enabled.");
                    } else write_status("WARNING: Map stroke installer hook enable failed: " + std::to_string(status));
                }
            }
        }
        // The attachment hook serves both identification modes: native-ID
        // captures widget identities; name-based mode primes text styling.
        if (g_textBlockClass && g_setFontFn && g_setColorFn) {
            g_addMapLabelAddress = reinterpret_cast<void*>(g_nativeFunctions.addMapLabel);
            if (is_executable_address(g_addMapLabelAddress)) {
                status = MH_CreateHook(g_addMapLabelAddress,
                    reinterpret_cast<void*>(&hooked_add_map_label),
                    reinterpret_cast<void**>(&g_originalAddMapLabel));
                if (status == MH_OK) {
                    m_addLabelHookCreated = true;
                    status = MH_EnableHook(g_addMapLabelAddress);
                    if (status == MH_OK) {
                        m_addLabelHooked = true;
                        write_status(g_idLabelStyleEnabled
                            ? "Map-label attachment capture enabled (ID default)."
                            : "Pre-attachment name-style hook enabled.");
                    } else write_status("WARNING: Pre-attachment label hook enable failed: " +
                                        std::to_string(status));
                } else write_status("WARNING: Pre-attachment label hook create failed: " +
                                    std::to_string(status));
            } else write_status("WARNING: Label attachment function is not executable.");
        }
        // Rebuild-end styling hook is optional; failure to install it does not
        // prevent the stroke-install hook from operating.
        if (g_textBlockClass && g_setFontFn && g_setColorFn) {
            g_fullMapRebuildAddress = reinterpret_cast<void*>(g_nativeFunctions.fullMapRebuild);
            if (is_executable_address(g_fullMapRebuildAddress)) {
                status = MH_CreateHook(g_fullMapRebuildAddress,
                    reinterpret_cast<void*>(&hooked_full_map_rebuild),
                    reinterpret_cast<void**>(&g_originalFullMapRebuild));
                if (status == MH_OK) {
                    m_rebuildHookCreated = true;
                    status = MH_EnableHook(g_fullMapRebuildAddress);
                    if (status == MH_OK) {
                        m_rebuildHooked = true;
                        write_status("Rebuild-end label restyle hook enabled.");
                        install_along_label_hooks();
                    } else write_status("WARNING: Rebuild-end hook enable failed: " +
                                        std::to_string(status));
                } else write_status("WARNING: Rebuild-end hook create failed: " +
                                    std::to_string(status));
            } else write_status("WARNING: Rebuild function is not executable.");
        }
    }

    // Names along trails need the paint, stroke-install and rebuild hooks plus
    // one that follows the camera. If any is missing the feature stays off.
    void install_along_label_hooks() {
        std::uintptr_t camera = 0, symbol = 0;
        if (!m_paintHooked || !m_labelHooked || !resolve_along_label_functions() ||
            !resolve_unique_signature("map_camera_update",
                "48 89 5C 24 20 55 56 57 48 8D AC 24 A0 FE FF FF 48 81 EC 60 02 00 00 "
                "44 0F 29 8C 24 20 02 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 E0 00 00 00 "
                "48 8B F9 44 0F 28 C9 48 81 C1 78 05 00 00 E8",
                g_codeSpans, g_moduleBase, camera)) {
            write_status("WARNING: Trail names along the line are unavailable.");
            return;
        }
        g_updateMapCameraAddress = reinterpret_cast<void*>(camera);
        m_cameraHookCreated = MH_CreateHook(g_updateMapCameraAddress,
            reinterpret_cast<void*>(&hooked_update_map_camera),
            reinterpret_cast<void**>(&g_originalUpdateMapCamera)) == MH_OK;
        m_cameraHooked = m_cameraHookCreated && MH_EnableHook(g_updateMapCameraAddress) == MH_OK;
        if (!m_cameraHooked) {
            write_status("WARNING: Camera hook failed; trail names along the line are unavailable.");
            return;
        }
        g_along.ready = true;
        write_status("Trail names along the line are available.");
        resolve_world_functions();
        resolve_ground_functions();
        resolve_look();
        install_sky_hooks();
        g_groundShading = g_ground.ready; // otherwise keep the painted shading
        install_shading_hook();
        install_legend_hook();
        install_information_hooks();
        install_view_hooks();
        install_slider_hook();
        // Optional: without it, difficulty symbols may show under a name.
        if (!resolve_unique_signature("map_symbol_painter",
                "48 8B C4 48 89 58 10 48 89 78 18 55 48 8D A8 B8 FE FF FF 48 81 EC 40 02 00 00 "
                "0F 29 70 E8 0F 29 78 D8 44 0F 29 40 C8 44 0F 29 48 B8 44 0F 29 50 A8 44 0F 29 58 98 "
                "44 0F 29 60 88 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 C0 00 00 00 4C 8B 01",
                g_codeSpans, g_moduleBase, symbol)) return;
        g_paintSymbolAddress = reinterpret_cast<void*>(symbol);
        m_symbolHookCreated = MH_CreateHook(g_paintSymbolAddress,
            reinterpret_cast<void*>(&hooked_paint_symbol),
            reinterpret_cast<void**>(&g_originalPaintSymbol)) == MH_OK;
        m_symbolHooked = m_symbolHookCreated && MH_EnableHook(g_paintSymbolAddress) == MH_OK;
        write_status(std::string("Difficulty-symbol hook ") + (m_symbolHooked ? "enabled." : "failed."));
    }

    // Shaded bowls: the game's area painter, called from a hook on the stroke
    // layer's paint function so that areas go underneath all lines. Optional.
    void install_shading_hook() {
        std::uintptr_t area = 0, paint = 0;
        if (!g_world.projectionReady ||
            !resolve_unique_signature("map_area_painter",
                "4C 8B DC 55 56 41 54 41 55 41 56 49 8D 6B A8 48 81 EC 30 01 00 00 "
                "48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 45 F8 41 83 79 08 03 4D 8B F1",
                g_codeSpans, g_moduleBase, area) ||
            !resolve_unique_signature("map_layer_painter",
                "48 8B C4 4C 89 48 20 4C 89 40 18 48 89 50 10 48 89 48 08 55 53 56 57 41 55 "
                "41 56 41 57 48 8D A8 68 FE FF FF 48 81 EC 60 02 00 00 48 8B 99 38 03 00 00",
                g_codeSpans, g_moduleBase, paint)) {
            write_status("WARNING: Shaded bowls are unavailable.");
            return;
        }
        // The area painter's only call with these arguments passes its triangles
        // to the engine. Follow it and check the start of the function it calls.
        constexpr std::array<std::uint8_t, 17> kCall{0x41, 0x8B, 0xD5, 0x48, 0x89, 0x5C, 0x24, 0x28,
            0x49, 0x8B, 0xCC, 0x48, 0x89, 0x44, 0x24, 0x20, 0xE8};
        constexpr std::array<std::uint8_t, 20> kStart{0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55,
            0x41, 0x56, 0x48, 0x8D, 0x6C, 0x24, 0xF9, 0x48, 0x81, 0xEC, 0xB8, 0x00};
        std::array<std::uint8_t, 0x400> code{};
        std::array<std::uint8_t, kStart.size()> start{};
        std::uintptr_t triangles = 0;
        if (read_at(area, code)) {
            const auto call = std::search(code.begin(), code.end() - 4, kCall.begin(), kCall.end());
            if (call != code.end() - 4) {
                const auto next = static_cast<std::size_t>(call - code.begin()) + kCall.size() + 4;
                std::int32_t distance = 0;
                std::memcpy(&distance, code.data() + next - 4, sizeof(distance));
                triangles = area + next + static_cast<std::intptr_t>(distance);
            }
        }
        if (!triangles || !is_executable_address(reinterpret_cast<void*>(triangles)) ||
            !read_at(triangles, start) || start != kStart) {
            write_status("WARNING: Triangle function not recognised; shaded bowls are unavailable.");
            return;
        }
        g_makeTrianglesAddress = reinterpret_cast<void*>(triangles);
        m_trianglesHookCreated = MH_CreateHook(g_makeTrianglesAddress,
            reinterpret_cast<void*>(&hooked_make_triangles),
            reinterpret_cast<void**>(&g_originalMakeTriangles)) == MH_OK;
        m_trianglesHooked = m_trianglesHookCreated && MH_EnableHook(g_makeTrianglesAddress) == MH_OK;
        if (!m_trianglesHooked) {
            write_status("WARNING: Triangle hook failed; shaded bowls are unavailable.");
            return;
        }
        g_paintArea = reinterpret_cast<PaintAreaFn>(area);
        // Terrain parks behind mountains. Optional.
        if (MH_CreateHook(reinterpret_cast<void*>(area), reinterpret_cast<void*>(&hooked_paint_area),
                          reinterpret_cast<void**>(&g_originalPaintArea)) == MH_OK) {
            m_viewHooks.push_back(reinterpret_cast<void*>(area));
            if (MH_EnableHook(reinterpret_cast<void*>(area)) != MH_OK) g_originalPaintArea = nullptr;
        }
        if (!g_originalPaintArea) write_status("WARNING: Terrain parks will show through mountains.");
        g_paintStrokeLayerAddress = reinterpret_cast<void*>(paint);
        m_layerHookCreated = MH_CreateHook(g_paintStrokeLayerAddress,
            reinterpret_cast<void*>(&hooked_paint_stroke_layer),
            reinterpret_cast<void**>(&g_originalPaintStrokeLayer)) == MH_OK;
        m_layerHooked = m_layerHookCreated && MH_EnableHook(g_paintStrokeLayerAddress) == MH_OK;
        // The painter's own checks of the highlighted trails: flag, entries and stride.
        std::array<std::uint8_t, 0x400> painter{};
        const auto uses = [&](std::initializer_list<std::uint8_t> bytes) {
            return std::search(painter.begin(), painter.end(), bytes.begin(), bytes.end()) != painter.end();
        };
        g_highlightReadable = read_at(paint, painter) &&
            uses({0x4D, 0x8D, 0x9D, 0xA8, 0x03, 0x00, 0x00}) &&
            uses({0x49, 0x8B, 0x8D, 0x58, 0x03, 0x00, 0x00}) &&
            uses({0x48, 0x8D, 0x04, 0x40, 0x44, 0x39, 0x04, 0x81});
        if (!g_highlightReadable)
            write_status("WARNING: Bowl areas will not fade while other trails are highlighted.");
        write_status(std::string("Shaded-bowl hook ") + (m_layerHooked ? "enabled." : "failed."));
    }

    // Legend rows for this mod's symbols. Optional, and only possible if the
    // samples can be drawn.
    void install_legend_hook() {
        std::uintptr_t build = 0, row = 0, sample = 0;
        if (!m_layerHooked ||
            !resolve_unique_signature("legend_builder",
                "4C 8B DC 55 56 49 8D AB B8 FE FF FF 48 81 EC 38 02 00 00 48 8B 05 ?? ?? ?? ?? "
                "48 33 C4 48 89 85 D0 00 00 00 48 8B F1 48 8B 89 E8 04 00 00",
                g_codeSpans, g_moduleBase, build) ||
            !resolve_unique_signature("legend_row_maker",
                "48 89 5C 24 10 48 89 6C 24 18 56 57 41 54 41 56 41 57 48 83 EC 70 "
                "48 8B 99 C0 02 00 00 48 8B F1 45 33 E4 33 C9 4C 89 A4 24 A0 00 00 00 "
                "45 0F B6 F9 4D 8B F0 48 8B EA E8",
                g_codeSpans, g_moduleBase, row) ||
            !resolve_unique_signature("legend_sample_maker",
                "48 89 5C 24 18 55 56 57 48 83 EC 30 48 8B 99 C0 02 00 00 33 ED 33 C9 "
                "48 89 6C 24 50 49 8B F0 48 8B FA E8",
                g_codeSpans, g_moduleBase, sample)) {
            write_status("WARNING: Legend rows are unavailable.");
            return;
        }
        // The row maker must count its rows where this plugin expects them.
        constexpr std::array<std::uint8_t, 6> kReadCount{0x8B, 0x86, 0x08, 0x05, 0x00, 0x00};
        constexpr std::array<std::uint8_t, 6> kWriteCount{0x89, 0x8E, 0x08, 0x05, 0x00, 0x00};
        std::array<std::uint8_t, 0x2D8> code{};
        const auto contains = [&](const auto& bytes) {
            return std::search(code.begin(), code.end(), bytes.begin(), bytes.end()) != code.end();
        };
        if (!read_at(row, code) || !contains(kReadCount) || !contains(kWriteCount)) {
            write_status("WARNING: Legend row list not recognised; legend rows are unavailable.");
            return;
        }
        // Pointing at a row. Optional: without it the rows do not react.
        std::uintptr_t highlight = 0;
        if (resolve_unique_signature("legend_highlighter",
                "4C 8B DC 55 49 8D 6B A1 48 81 EC 00 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 "
                "48 89 45 E7 49 89 5B 10 49 89 73 18 48 8B F1 49 89 7B 20 48 81 C1 78 05 00 00",
                g_codeSpans, g_moduleBase, highlight)) {
            std::array<std::uint8_t, 0x400> body{};
            const auto has = [&](std::initializer_list<std::uint8_t> bytes) {
                return std::search(body.begin(), body.end(), bytes.begin(), bytes.end()) != body.end();
            };
            // The hovered row, the record table and the number tested for parks.
            if (read_at(highlight, body) && has({0x48, 0x63, 0x86, 0x10, 0x05, 0x00, 0x00}) &&
                has({0x48, 0x03, 0x57, 0x70}) && has({0x83, 0xBA, 0x80, 0x00, 0x00, 0x00, 0x00})) {
                // Its first call resolves the weak pointer to the records. The
                // result is kept in rdi and tested.
                constexpr std::array<std::uint8_t, 6> kAfterCall{0x48, 0x8B, 0xF8, 0x48, 0x85, 0xC0};
                constexpr std::array<std::uint8_t, 7> kResolver{0x44, 0x8B, 0x49, 0x04, 0x45, 0x85, 0xC9};
                const auto after = std::search(body.begin() + 5, body.end(),
                                               kAfterCall.begin(), kAfterCall.end());
                std::array<std::uint8_t, 7> start{};
                if (after != body.end() && *(after - 5) == 0xE8) {
                    const auto next = static_cast<std::size_t>(after - body.begin());
                    std::int32_t distance = 0;
                    std::memcpy(&distance, body.data() + next - 4, sizeof(distance));
                    const auto resolver = highlight + next + static_cast<std::intptr_t>(distance);
                    if (is_executable_address(reinterpret_cast<void*>(resolver)) &&
                        read_at(resolver, start) && start == kResolver)
                        g_resolveWeakObject = reinterpret_cast<ResolveWeakObjectFn>(resolver);
                }
            }
            // The list of rows, a row's kind, and the name or line under the mouse.
            g_hubTargetReadable = read_at(highlight, body) &&
                has({0x4C, 0x8B, 0x9E, 0x00, 0x05, 0x00, 0x00}) && has({0x43, 0x0F, 0xB6, 0x44, 0x93, 0x08}) &&
                has({0x4C, 0x8D, 0xBE, 0x68, 0x05, 0x00, 0x00, 0x41, 0x80, 0x3F, 0x01}) &&
                has({0x8B, 0x86, 0x6C, 0x05, 0x00, 0x00});
            if (!g_hubTargetReadable)
                write_status("WARNING: The easiest way down is unavailable.");
            if (g_resolveWeakObject) {
                g_highlightLegendAddress = reinterpret_cast<void*>(highlight);
                m_highlightHookCreated = MH_CreateHook(g_highlightLegendAddress,
                    reinterpret_cast<void*>(&hooked_highlight_legend),
                    reinterpret_cast<void**>(&g_originalHighlightLegend)) == MH_OK;
                m_highlightHooked = m_highlightHookCreated &&
                                    MH_EnableHook(g_highlightLegendAddress) == MH_OK;
            }
        }
        if (!m_highlightHooked) {
            g_originalHighlightLegend = nullptr;
            write_status("WARNING: This mod's legend rows will not highlight trails.");
        }
        g_addLegendRow = reinterpret_cast<AddLegendRowFn>(row);
        g_makeLegendSample = reinterpret_cast<MakeLegendSampleFn>(sample);
        g_buildLegendAddress = reinterpret_cast<void*>(build);
        m_legendHookCreated = MH_CreateHook(g_buildLegendAddress,
            reinterpret_cast<void*>(&hooked_build_legend),
            reinterpret_cast<void**>(&g_originalBuildLegend)) == MH_OK;
        m_legendHooked = m_legendHookCreated && MH_EnableHook(g_buildLegendAddress) == MH_OK;
        write_status(std::string("Legend hook ") + (m_legendHooked ? "enabled." : "failed."));
    }

    // The map takes every click for itself, so that dragging moves it, except on its
    // own button. Leave out the distance slider as well. Without this, no slider.
    void install_slider_hook() {
        std::uintptr_t press = 0;
        std::array<std::uint8_t, 7> first{}, second{};
        if (!resolve_unique_signature("map_mouse_press",
                "48 89 5C 24 18 48 89 6C 24 20 56 57 41 54 41 55 41 56 48 83 EC 30 33 F6 "
                "4C 89 7C 24 68 89 74 24 60 48 8B D9 48 8B 89 D8 04 00 00 4D 8B F1 4D 8B E8 48 8B EA",
                g_codeSpans, g_moduleBase, press) ||
            // Both of its uses of the byte that says whether the map takes clicks.
            !read_at(press + 0x8D, first) || !read_at(press + 0x13F, second) ||
            first != std::array<std::uint8_t, 7>{0x40, 0x38, 0xB3, 0x30, 0x05, 0x00, 0x00} ||
            second != std::array<std::uint8_t, 7>{0x80, 0xBB, 0x30, 0x05, 0x00, 0x00, 0x00}) {
            write_status("WARNING: Map clicks not recognised; the distance slider is unavailable.");
            return;
        }
        auto* target = reinterpret_cast<void*>(press);
        if (MH_CreateHook(target, reinterpret_cast<void*>(&hooked_map_mouse_press),
                          reinterpret_cast<void**>(&g_originalMapMousePress)) != MH_OK) return;
        m_viewHooks.push_back(target);
        g_slider.clicks = MH_EnableHook(target) == MH_OK;
        write_status(std::string("Distance slider ") + (g_slider.clicks ? "available." : "unavailable."));
    }

    // All four map views, and keys that go round them. Optional.
    void install_view_hooks() {
        std::uintptr_t faces = 0, next = 0, back = 0;
        if (!resolve_unique_signature("map_view_faces",
                "48 89 5C 24 18 55 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 30 FE FF FF "
                "48 81 EC D0 02 00 00 44 0F 29 84 24 A0 02 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 "
                "48 89 85 80 01 00 00 45 33 F6 48 89 55 E0 44 89 74 24 58 4D 8D 61 0C 49 8B D9 "
                "48 8B F2 4C 8B E9 41 8B 51 08 49 8B F8",
                g_codeSpans, g_moduleBase, faces) ||
            !resolve_unique_signature("map_next_face",
                "41 56 48 83 EC 30 44 8B B1 E0 05 00 00 44 03 F2 0F 88 ?? ?? ?? ?? "
                "44 3B B1 DC 05 00 00 0F 8D ?? ?? ?? ?? 48 89 5C 24 40 48 8D 99 60 04 00 00",
                g_codeSpans, g_moduleBase, next) ||
            !resolve_unique_signature("map_turn_back",
                "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 83 B9 B0 00 00 00 00 8B FA "
                "48 8B F1 75 71 E8 ?? ?? ?? ?? 48 85 C0 75 67 33 DB 32 C9 48 85 DB 0F 84 99 00 00 00 "
                "03 BB B0 00 00 00 84 C9 0F 84 8B 00 00 00 85 FF 0F 88 83 00 00 00 "
                "3B BB A8 00 00 00 7D 7B",
                g_codeSpans, g_moduleBase, back)) {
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
            write_status("WARNING: Map view functions are not where expected; "
                         "the map keeps the game's own views.");
            return;
        }
        const auto hook = [this](std::uintptr_t address, void* detour, void** original) {
            auto* target = reinterpret_cast<void*>(address);
            if (MH_CreateHook(target, detour, original) != MH_OK) return false;
            m_viewHooks.push_back(target);
            return MH_EnableHook(target) == MH_OK;
        };
        const bool views = hook(faces, reinterpret_cast<void*>(&hooked_compute_faces),
                                reinterpret_cast<void**>(&g_originalComputeFaces));
        const bool keys = hook(next, reinterpret_cast<void*>(&hooked_next_face),
                               reinterpret_cast<void**>(&g_originalNextFace));
        const bool backKeys = hook(back, reinterpret_cast<void*>(&hooked_turn_back),
                                   reinterpret_cast<void**>(&g_originalTurnBack));
        const auto state = [](bool ok) { return ok ? "ready" : "failed"; };
        write_status(std::string("Map views: all four sides=") + state(views) +
                     ", keys go round=" + state(keys && backKeys));
    }

    // The clear sky of the Painted look. Optional: without it, the map shows the
    // real time and weather.
    void install_sky_hooks() {
        std::uintptr_t sky = 0, picture = 0;
        const auto uses = [](std::uintptr_t function, std::initializer_list<std::uint8_t> bytes) {
            std::array<std::uint8_t, 0x1800> code{}; // and the functions that follow it
            return read_at(function, code) &&
                   std::search(code.begin(), code.end(), bytes.begin(), bytes.end()) != code.end();
        };
        const bool found = resolve_clear_sky() &&
            resolve_unique_signature("sky_tick",
                "40 53 48 81 EC 90 00 00 00 48 8B D9 E8 ?? ?? ?? ?? 48 8B CB E8 ?? ?? ?? ?? "
                "48 8B C8 E8 ?? ?? ?? ?? 84 C0 75 10 48 8B CB 48 81 C4 90 00 00 00 5B E9 ?? ?? ?? ?? "
                "48 8B 8B 60 05 00 00 48 85 C9 0F 84",
                g_codeSpans, g_moduleBase, sky) &&
            resolve_unique_signature("weather_picture",
                "40 55 57 48 81 EC 98 00 00 00 48 8B F9 E8 ?? ?? ?? ?? 48 8B E8 48 85 C0 0F 84 ?? ?? ?? ?? "
                "8B 40 0C 48 89 B4 24 90 00 00 00 33 F6 3B 05 ?? ?? ?? ?? 7D 1F",
                g_codeSpans, g_moduleBase, picture);
        // Where the weather keeps its strength, rain, gust, kind and "at once", and
        // the controller its moods.
        const bool checked = found && g_sky.time == 0x560 &&
            uses(sky, {0xF3, 0x0F, 0x10, 0x80, 0xD8, 0x00, 0x00, 0x00}) &&
            uses(sky, {0xF3, 0x0F, 0x10, 0x88, 0xDC, 0x00, 0x00, 0x00}) &&
            uses(sky, {0xF3, 0x0F, 0x10, 0xB0, 0xE4, 0x00, 0x00, 0x00}) &&
            uses(sky, {0x4C, 0x8B, 0x8B, 0x00, 0x03, 0x00, 0x00, 0x44, 0x8B, 0xF0, 0x4D, 0x85, 0xC9}) &&
            uses(sky, {0x44, 0x89, 0xB3, 0xBC, 0x04, 0x00, 0x00, 0x89, 0x93, 0xC0, 0x04, 0x00, 0x00}) &&
            uses(picture, {0x48, 0x8B, 0x87, 0x90, 0x00, 0x00, 0x00, 0x44, 0x0F, 0xB6, 0x38}) &&
            uses(picture, {0xF3, 0x0F, 0x10, 0xB7, 0xD8, 0x00, 0x00, 0x00}) &&
            uses(picture, {0x80, 0xBF, 0xE8, 0x00, 0x00, 0x00, 0x00});
        const auto hook = [this](std::uintptr_t address, void* detour, void** original) {
            auto* target = reinterpret_cast<void*>(address);
            if (MH_CreateHook(target, detour, original) != MH_OK) return false;
            m_viewHooks.push_back(target);
            return MH_EnableHook(target) == MH_OK;
        };
        g_sky.ready = checked &&
            hook(sky, reinterpret_cast<void*>(&hooked_sky_tick),
                 reinterpret_cast<void**>(&g_originalSkyTick)) &&
            hook(picture, reinterpret_cast<void*>(&hooked_weather_picture),
                 reinterpret_cast<void**>(&g_originalWeatherPicture));
        write_status(g_sky.ready ? "Clear sky for the Painted look: ready"
                                 : "WARNING: The Painted look keeps the real time and weather.");
        if (g_sky.ready)
            write_status(resolve_haze() ? "Painted distance: ready"
                                        : "WARNING: The Painted look leaves the game's fog alone.");
    }

    // Closing times, facility symbols and run totals. Each is optional.
    void install_information_hooks() {
        std::uintptr_t lift = 0, area = 0, hour = 0, distance = 0;
        resolve_information_functions();
        if (!g_info.textReady) {
            write_status("WARNING: Lift times, hub symbols and run totals are unavailable.");
            return;
        }
        if (resolve_unique_signature("distance_text",
                "48 8B C4 48 89 58 10 48 89 70 18 48 89 78 20 55 41 56 41 57 48 8D 68 A1 "
                "48 81 EC E0 00 00 00 C7 45 67 00 00 00 00 48 8B F9 80 3D ?? ?? ?? ?? 02 "
                "48 8D 4D 97 0F 29 70 D8 0F 28 F1 75 65 E8",
                g_codeSpans, g_moduleBase, distance))
            g_distanceText = reinterpret_cast<DistanceTextFn>(distance);
        if (resolve_unique_signature("hour_text",
                "40 55 53 41 54 41 56 48 8D 6C 24 C1 48 81 EC A8 00 00 00 45 33 E4 F3 0F 58 C9 "
                "44 89 65 6F B8 AB AA AA 2A 4C 8B F1 F3 0F 58 0D ?? ?? ?? ?? F3 44 0F 2D C1 "
                "41 D1 F8 41 F7 E8 C1 FA 02",
                g_codeSpans, g_moduleBase, hour))
            g_hourText = reinterpret_cast<HourTextFn>(hour);
        // The call that adds a peak's altitude to the map, after its text was made.
        std::uintptr_t peak = 0;
        constexpr std::uintptr_t kAfterPeakCall = 0x61;
        if (resolve_unique_signature("peak_marker_attachment",
                "41 B8 0B 00 00 00 48 8D 85 90 00 00 00 4C 89 BD 90 00 00 00 48 89 44 24 28 "
                "48 8B 8F C0 02 00 00 F3 44 0F 11 6C 24 20 0F 29 85 80 00 00 00 E8 ?? ?? ?? ?? "
                "48 8B D0 49 8B CC E8 ?? ?? ?? ?? 4D 85 E4 0F 84 ?? ?? ?? ?? 83 7C 24 58 00 "
                "0F 84 ?? ?? ?? ?? 48 8B 8F 20 05 00 00 49 8B D4 E8 ?? ?? ?? ?? 49 8B CC E8",
                g_codeSpans, g_moduleBase, peak))
            g_peakMarkerReturn = peak + kAfterPeakCall;
        // Area symbols need the lift hook too: it finds the game's symbol font.
        if (resolve_unique_signature("lift_label_maker",
                "40 55 53 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 B8 48 81 EC 48 01 00 00 "
                "48 8B 99 C0 02 00 00 4C 8B F1 45 33 ED 33 C9 4C 89 AD 90 00 00 00 45 0F B6 E0 "
                "4C 8B FA E8",
                g_codeSpans, g_moduleBase, lift)) {
            g_makeLiftLabelAddress = reinterpret_cast<void*>(lift);
            m_liftLabelHookCreated = MH_CreateHook(g_makeLiftLabelAddress,
                reinterpret_cast<void*>(&hooked_make_lift_label),
                reinterpret_cast<void**>(&g_originalMakeLiftLabel)) == MH_OK;
            m_liftLabelHooked = m_liftLabelHookCreated &&
                                MH_EnableHook(g_makeLiftLabelAddress) == MH_OK;
        }
        if (m_liftLabelHooked && resolve_unique_signature("area_label_maker",
                "40 55 53 56 57 41 54 41 56 41 57 48 8D 6C 24 D0 48 81 EC 30 01 00 00 "
                "48 8B 99 C0 02 00 00 48 8B F9 45 33 E4 33 C9 4C 89 65 70 4D 8B F0 48 8B F2 E8",
                g_codeSpans, g_moduleBase, area)) {
            g_makeAreaLabelAddress = reinterpret_cast<void*>(area);
            m_areaLabelHookCreated = MH_CreateHook(g_makeAreaLabelAddress,
                reinterpret_cast<void*>(&hooked_make_area_label),
                reinterpret_cast<void**>(&g_originalMakeAreaLabel)) == MH_OK;
            m_areaLabelHooked = m_areaLabelHookCreated &&
                                MH_EnableHook(g_makeAreaLabelAddress) == MH_OK;
        }
        const auto state = [](bool ok) { return ok ? "ready" : "unavailable"; };
        write_status(std::string("Map information: lift times=") +
                     state(m_liftLabelHooked && g_hourText && g_info.liftsReady) +
                     ", hub symbols and signs=" + state(m_areaLabelHooked && g_info.buildingsReady) +
                     ", altitude markers=" + state(g_peakMarkerReturn != 0) +
                     ", run totals=" + state(g_distanceText && g_info.legendRows));
    }

    // Called after this mod's own Lua script (Scripts/main.lua) has started.
    void on_lua_start(RC::LuaMadeSimple::Lua& lua,
                      RC::LuaMadeSimple::Lua& main_lua,
                      RC::LuaMadeSimple::Lua& async_lua,
                      RC::LuaMadeSimple::Lua* hook_lua) override {
        lua.register_function("ResortMapViewTweaks_StyleSpinner", &lua_style_spinner);
        main_lua.register_function("ResortMapViewTweaks_StyleSpinner", &lua_style_spinner);
        async_lua.register_function("ResortMapViewTweaks_StyleSpinner", &lua_style_spinner);
        if (hook_lua)
            hook_lua->register_function("ResortMapViewTweaks_StyleSpinner", &lua_style_spinner);
        write_status("Lua bridge registered: ResortMapViewTweaks_StyleSpinner");
    }

    ~ResortMapViewTweaks() override {
        for (auto* target : m_viewHooks) {
            MH_DisableHook(target);
            MH_RemoveHook(target);
        }
        if (m_areaLabelHooked) MH_DisableHook(g_makeAreaLabelAddress);
        if (m_areaLabelHookCreated) MH_RemoveHook(g_makeAreaLabelAddress);
        if (m_liftLabelHooked) MH_DisableHook(g_makeLiftLabelAddress);
        if (m_liftLabelHookCreated) MH_RemoveHook(g_makeLiftLabelAddress);
        if (m_highlightHooked) MH_DisableHook(g_highlightLegendAddress);
        if (m_highlightHookCreated) MH_RemoveHook(g_highlightLegendAddress);
        if (m_legendHooked) MH_DisableHook(g_buildLegendAddress);
        if (m_legendHookCreated) MH_RemoveHook(g_buildLegendAddress);
        if (m_layerHooked) MH_DisableHook(g_paintStrokeLayerAddress);
        if (m_layerHookCreated) MH_RemoveHook(g_paintStrokeLayerAddress);
        if (m_trianglesHooked) MH_DisableHook(g_makeTrianglesAddress);
        if (m_trianglesHookCreated) MH_RemoveHook(g_makeTrianglesAddress);
        if (m_symbolHooked) MH_DisableHook(g_paintSymbolAddress);
        if (m_symbolHookCreated) MH_RemoveHook(g_paintSymbolAddress);
        if (m_cameraHooked) MH_DisableHook(g_updateMapCameraAddress);
        if (m_cameraHookCreated) MH_RemoveHook(g_updateMapCameraAddress);
        if (m_addLabelHooked) MH_DisableHook(g_addMapLabelAddress);
        if (m_addLabelHookCreated) MH_RemoveHook(g_addMapLabelAddress);
        if (m_rebuildHooked) MH_DisableHook(g_fullMapRebuildAddress);
        if (m_rebuildHookCreated) MH_RemoveHook(g_fullMapRebuildAddress);
        if (m_labelHooked) MH_DisableHook(g_installMapStrokesAddress);
        if (m_labelHookCreated) MH_RemoveHook(g_installMapStrokesAddress);
        if (m_paintHooked) MH_DisableHook(g_paintLineAddress);
        if (m_paintHookCreated) MH_RemoveHook(g_paintLineAddress);
        if (m_hooked) MH_DisableHook(g_hookAddress);
        if (m_hookCreated) MH_RemoveHook(g_hookAddress);
        if (m_minhookReady) MH_Uninitialize();
    }

private:
    std::vector<void*> m_viewHooks;
    bool m_areaLabelHookCreated = false;
    bool m_areaLabelHooked = false;
    bool m_liftLabelHookCreated = false;
    bool m_liftLabelHooked = false;
    bool m_highlightHookCreated = false;
    bool m_highlightHooked = false;
    bool m_legendHookCreated = false;
    bool m_legendHooked = false;
    bool m_trianglesHookCreated = false;
    bool m_trianglesHooked = false;
    bool m_layerHookCreated = false;
    bool m_layerHooked = false;
    bool m_symbolHookCreated = false;
    bool m_symbolHooked = false;
    bool m_cameraHookCreated = false;
    bool m_cameraHooked = false;
    bool m_addLabelHookCreated = false;
    bool m_addLabelHooked = false;
    bool m_rebuildHookCreated = false;
    bool m_rebuildHooked = false;
    bool m_labelHookCreated = false;
    bool m_labelHooked = false;
    bool m_paintHookCreated = false;
    bool m_paintHooked = false;
    bool m_minhookReady = false;
    bool m_hookCreated = false;
    bool m_hooked = false;
};

extern "C" {
    __declspec(dllexport) RC::CppUserModBase* start_mod() {
        return new ResortMapViewTweaks();
    }
    __declspec(dllexport) void uninstall_mod(RC::CppUserModBase* mod) {
        delete mod;
    }
}
