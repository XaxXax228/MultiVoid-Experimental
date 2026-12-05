#include "ue_wrap/devices/drawing_canvas.h"

#include "ue_wrap/actors/notebook.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/field_io.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/types.h"
#include "ue_wrap/desk/device_screen.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/world/world_singleton.h"

#include <cstddef>
#include <cstring>

namespace ue_wrap::drawing_canvas {
namespace {
namespace R = reflection;
namespace N = notebook;

R::InstanceOffset g_child{L"whiteboardObj"}, g_target{L"rt"}, g_widget{L"paperDraw"};
R::InstanceOffset g_mainPlayer{L"mainPlayer"};
R::InstanceOffset g_width{L"SizeX"}, g_height{L"SizeY"};
constexpr int32_t kMaxCanvasDimension = 4096;
constexpr int32_t kMaxPngBytes = 2 * 1024 * 1024;

template<class T>
T Read(void* obj, R::InstanceOffset& field) {
    const auto offset = obj ? field.Of(obj) : -1;
    T value{};
    if (offset >= 0) std::memcpy(&value, static_cast<uint8_t*>(obj) + offset, sizeof(value));
    return value;
}

void* Object(void* obj, R::InstanceOffset& field) {
    void* value = Read<void*>(obj, field);
    return value && R::IsLive(value) ? value : nullptr;
}

bool Is(void* obj, const wchar_t* type) {
    void* base = object_index::ClassByName(type);
    return obj && base && R::IsLive(obj) && R::IsDescendantOfAny(R::ClassOf(obj), &base, 1);
}

bool Bool(void* obj, const wchar_t* name) {
    int32_t byte = 0;
    uint8_t mask = 0;
    return obj && R::FindBoolProperty(R::ClassOf(obj), name, byte, mask) &&
           (static_cast<const uint8_t*>(obj)[byte] & mask);
}

void* FindFn(void* obj, const wchar_t* name) {
    return obj ? R::FindDispatchFunctionCached(R::ClassOf(obj), name) : nullptr;
}

void* Surface(void* prop) {
    if (N::IsDrawablePaper(prop)) return prop;
    return IsBoard(prop) ? Object(prop, g_child) : nullptr;
}

struct Size {
    int32_t x = 0;
    int32_t y = 0;

    bool Valid() const {
        return x > 0 && y > 0 && x <= kMaxCanvasDimension && y <= kMaxCanvasDimension;
    }
};

Size TargetSize(void* target) {
    return {Read<int32_t>(target, g_width), Read<int32_t>(target, g_height)};
}

uint32_t ReadBE32(const uint8_t* in) {
    return uint32_t(in[0]) << 24 | uint32_t(in[1]) << 16 | uint32_t(in[2]) << 8 | in[3];
}

bool PngMatches(const std::vector<uint8_t>& png, Size size) {
    constexpr uint8_t signature[] = {137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R'};
    // The target tells us the only dimensions the image decoder should ever allocate for this prop.
    return size.Valid() && png.size() >= 45 && png.size() <= kMaxPngBytes &&
           !std::memcmp(png.data(), signature, sizeof(signature)) &&
           ReadBE32(png.data() + 16) == static_cast<uint32_t>(size.x) &&
           ReadBE32(png.data() + 20) == static_cast<uint32_t>(size.y);
}

void* RenderingLibrary() {
    static void* cdo = nullptr;
    if (!cdo) cdo = R::FindClassDefaultObject(L"KismetRenderingLibrary");
    return cdo;
}

void* Import(void* prop, const std::vector<uint8_t>& png) {
    void* library = RenderingLibrary();
    ParamFrame frame(FindFn(library, L"ImportBufferAsTexture2D"));
    const auto n = static_cast<int32_t>(png.size());
    const field_io::TArrayView bytes{const_cast<uint8_t*>(png.data()), n, n};
    if (!frame.valid() || !frame.Set(L"WorldContextObject", prop) ||
        !frame.Set(L"Buffer", bytes) || !Call(library, frame)) return nullptr;
    return frame.Get<void*>(L"ReturnValue");
}

bool Blit(void* prop, void* target, void* texture, Size size) {
    void* lib = RenderingLibrary();
    ParamFrame begin(FindFn(lib, L"BeginDrawCanvasToRenderTarget"));
    ParamFrame end(FindFn(lib, L"EndDrawCanvasToRenderTarget"));
    const int32_t contextSize = begin.valid() ? R::FindParamSize(begin.function(), L"Context") : -1;
    if (!end.valid() || contextSize <= 0 || contextSize > 64 ||
        R::FindParamSize(end.function(), L"Context") != contextSize ||
        !begin.Set(L"WorldContextObject", prop) || !begin.Set(L"TextureRenderTarget", target) ||
        !end.Set(L"WorldContextObject", prop) || !Call(lib, begin)) return false;

    uint8_t context[64]{};
    begin.GetRaw(L"Context", context, contextSize);
    end.SetRaw(L"Context", context, contextSize);
    void* canvas = begin.Get<void*>(L"Canvas");
    ParamFrame draw(FindFn(canvas, L"K2_DrawTexture"));
    struct Vec2 { float x, y; };
    struct Color { float r, g, b, a; };
    const bool drawn = draw.valid() && draw.Set(L"RenderTexture", texture) &&
                       draw.Set(L"ScreenPosition", Vec2{0, 0}) &&
                       draw.Set(L"ScreenSize", Vec2{float(size.x), float(size.y)}) &&
                       draw.Set(L"CoordinatePosition", Vec2{0, 0}) &&
                       draw.Set(L"CoordinateSize", Vec2{1, 1}) &&
                       draw.Set(L"RenderColor", Color{1, 1, 1, 1}) &&
                       draw.Set(L"BlendMode", uint8_t{0}) &&
                       draw.Set(L"PivotPoint", Vec2{0.5f, 0.5f}) && Call(canvas, draw);
    const bool ended = Call(lib, end);
    return drawn && ended;
}

}  // namespace

bool IsBoard(void* prop) { return Is(prop, L"prop_whiteboard_C"); }
bool IsCanvas(void* prop) { return N::IsDrawablePaper(prop) || IsBoard(prop); }

void* CompletedStroke(void* caller, void* function) {
    if (!caller || !function) return nullptr;
    const auto& name = R::NameOf(function);
    if (R::NameEquals(name, L"updateDraw")) return N::PaperOf(caller);
    if (!R::NameEquals(name, L"initDraw") || !Is(caller, L"whiteboard_C")) return nullptr;
    void* board = engine::ParentActorOf(caller);
    return IsBoard(board) ? board : nullptr;
}

bool IsDrawing(void* prop) {
    if (IsBoard(prop)) return Bool(Surface(prop), L"active");
    void* widget = Object(world_singleton::Gamemode(), g_widget);
    return N::PaperOf(widget) == prop && prop && Bool(widget, L"isDraw");
}

bool AnyDrawing() {
    void* widget = Object(world_singleton::Gamemode(), g_widget);
    if (N::PaperOf(widget) && Bool(widget, L"isDraw")) return true;
    auto* cls = object_index::ClassByName(L"whiteboard_C");
    bool active = false;
    if (cls) object_index::ForEachInstance(cls, [](void* result, void* obj, int32_t) {
        if (world_identity::WorldOf(obj) == world_identity::CurrentWorld() && Bool(obj, L"active"))
            *static_cast<bool*>(result) = true;
    }, &active);
    return active;
}

bool ReadRenderTargetPng(void* target, std::vector<uint8_t>& png) {
    const Size size = TargetSize(target);
    if (!size.Valid()) return false;
    static void* cdo = nullptr;
    static void* function = nullptr;
    static std::vector<R::ParamInfo> params;
    if (!cdo) cdo = R::FindClassDefaultObject(L"LowEntryExtendedStandardLibrary");
    if (cdo && !function) {
        function = FindFn(cdo, L"TextureRenderTarget2DToBytes");
        if (function) params = R::FunctionParams(function);
    }
    // Same PNG exporter as whiteboard_C::TextureToString. The cooked call passes target, PNG,
    // a byte-array out reference and the quality parameter in that order.
    if (params.size() != 4 || params[0].size != sizeof(void*) || params[1].size != 1 ||
        params[2].size != sizeof(field_io::TArrayView) || params[3].size != sizeof(int32_t)) return false;
    ParamFrame frame(function);
    if (!frame.Set(params[0].name.c_str(), target) ||
        !frame.Set(params[1].name.c_str(), uint8_t{1}) ||
        !frame.Set(params[3].name.c_str(), int32_t{1})) return false;
    const bool called = Call(cdo, frame);
    const auto bytes = frame.Get<field_io::TArrayView>(params[2].name.c_str());
    png.clear();
    if (called && bytes.data && bytes.num > 0 && bytes.num <= bytes.max && bytes.num <= kMaxPngBytes)
        png.assign(bytes.data, bytes.data + bytes.num);
    R::EngineFree(bytes.data);
    return PngMatches(png, size);
}

bool CopyRenderTarget(void* owner, void* destination, void* source) {
    const Size size = TargetSize(destination);
    return owner && destination && source && destination != source && size.Valid() &&
           Blit(owner, destination, source, size);
}

bool WriteRenderTargetPng(void* owner, void* target, const std::vector<uint8_t>& png,
                          int32_t sourceWidth, int32_t sourceHeight) {
    const Size size = TargetSize(target);
    if (!owner || !size.Valid() || !PngMatches(png, {sourceWidth, sourceHeight})) return false;
    void* texture = Import(owner, png);
    return texture && Blit(owner, target, texture, size);
}

bool Capture(void* prop, std::vector<uint8_t>& png) {
    return ReadRenderTargetPng(Object(Surface(prop), g_target), png);
}

bool Apply(void* prop, const std::vector<uint8_t>& png) {
    void* target = Object(Surface(prop), g_target);
    const Size size = TargetSize(target);
    return WriteRenderTargetPng(prop, target, png, size.x, size.y);
}

bool PreparePaper(void* prop) {
    if (!N::IsDrawablePaper(prop)) return false;
    ParamFrame frame(FindFn(prop, L"initDraw"));
    return frame.valid() && Call(prop, frame);
}

bool OpenPaper(void* prop, void* pencil) {
    if (!N::IsDrawablePaper(prop) || !pencil) return false;
    void* gm = world_singleton::Gamemode();
    void* player = Object(gm, g_mainPlayer);
    if (!player) return false;
    void* widget = Object(gm, g_widget);
    void* active = device_screen::ReadActiveInterface(player);
    if (active) return active == widget && N::PaperOf(widget) == prop;
    ParamFrame frame(FindFn(gm, L"enterDrawPaper"));
    if (!frame.valid()) return false;
    const auto params = R::FunctionParams(frame.function());
    if (params.size() != 2 || params[0].size != sizeof(void*) || params[1].size != sizeof(void*) ||
        !frame.Set(params[0].name.c_str(), prop) || !frame.Set(params[1].name.c_str(), pencil) ||
        !Call(gm, frame)) return false;
    widget = Object(gm, g_widget);
    return widget && device_screen::ReadActiveInterface(player) == widget && N::PaperOf(widget) == prop;
}

}  // namespace ue_wrap::drawing_canvas
