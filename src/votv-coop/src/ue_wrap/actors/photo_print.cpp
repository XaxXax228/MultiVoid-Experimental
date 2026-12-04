#include "ue_wrap/actors/photo_print.h"
#include "ue_wrap/actors/save_record.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/facts/function_row.h"
#include "ue_wrap/world/world_singleton.h"
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace ue_wrap::photo_print {
namespace {
namespace R = ue_wrap::reflection;
namespace SG = ue_wrap::script_gate;
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
constexpr int kMaxBytes = 2 * 1024 * 1024;
constexpr int kMaxAlbum = 200000;
// struct_byteImage contains only bytes_3_E9E39AC546977B90F68795B3AFCC4D49, a TArray<uint8>.
struct Array {
    void* data;
    int num, capacity;
};
static_assert(sizeof(Array) == 16);
bool HeaderOk(const Array& a, int max) {
    return a.num >= 0 && a.num <= max && a.capacity >= a.num && a.capacity <= 2 * max &&
           (a.data ? save_record::PlausibleObjPtr(a.data) : a.capacity == 0);
}
struct Field {
    const wchar_t* name;
    void* cls = nullptr;
    int offset = -1;
    void* At(void* obj) {
        if (!obj) {
            return nullptr;
        }
        void* c = R::ClassOf(obj);
        if (c != cls) {
            cls = c;
            offset = R::FindPropertyOffset(c, name);
        }
        return offset >= 0 ? static_cast<uint8_t*>(obj) + offset : nullptr;
    }
};
Field saveField{L"saveSlot"}, physicalField{L"photos_phys"}, galleryField{L"photos"}, indexField{L"index"},
    originalField{L"originalIndex"};
void* Save() {
    void* gm = world_singleton::Gamemode();
    auto** value = static_cast<void**>(saveField.At(gm));
    return value && *value && R::IsLive(*value) ? *value : nullptr;
}
Array* Album(void* slot, Field& field) {
    auto* a = static_cast<Array*>(field.At(slot));
    return a && HeaderOk(*a, kMaxAlbum) ? a : nullptr;
}
const Array* Cell(const Array* rows, int index) {
    if (!rows || index < 0 || index >= rows->num) {
        return nullptr;
    }
    const auto* c = static_cast<const Array*>(rows->data) + index;
    return HeaderOk(*c, kMaxBytes) ? c : nullptr;
}
bool Same(const Array* a, const std::vector<uint8_t>& b) {
    return a && a->num == static_cast<int>(b.size()) &&
           (!a->num || std::memcmp(a->data, b.data(), b.size()) == 0);
}
bool Copy(const Array* cell, std::vector<uint8_t>& out) {
    if (!cell || !cell->num) {
        return false;
    }
    const auto* b = static_cast<const uint8_t*>(cell->data);
    out.assign(b, b + cell->num);
    return true;
}
bool Write(Array& a, const std::vector<uint8_t>& b) {
    if (b.empty() || b.size() > kMaxBytes || !HeaderOk(a, kMaxBytes)) {
        return false;
    }
    if (a.capacity < static_cast<int>(b.size())) {
        void* buffer = save_record::AllocZeroed(b.size(), 1);
        if (!buffer) {
            return false;
        }
        std::memcpy(buffer, b.data(), b.size());
        void* old = a.data;
        a = {buffer, static_cast<int>(b.size()), static_cast<int>(b.size())};
        if (old) {
            R::EngineFree(old);
        }
    } else {
        std::memcpy(a.data, b.data(), b.size());
        a.num = static_cast<int>(b.size());
    }
    return true;
}
int Place(Array* album, const std::vector<uint8_t>& jpeg, int omit) {
    if (!album || jpeg.empty() || jpeg.size() > kMaxBytes) {
        return -1;
    }
    int empty = -1;
    for (int i = 0; i < album->num; ++i) {
        if (i == omit) {
            continue;
        }
        const Array* c = Cell(album, i);
        if (Same(c, jpeg)) {
            return i;
        }
        if (c && c->num == 0 && empty < 0) {
            empty = i;
        }
    }
    if (empty >= 0) {
        return Write(static_cast<Array*>(album->data)[empty], jpeg) ? empty : -1;
    }
    if (album->num >= kMaxAlbum) {
        return -1;
    }
    Array row{};
    if (!Write(row, jpeg)) {
        return -1;
    }
    if (album->num == album->capacity) {
        const int cap = (std::min)(kMaxAlbum, (std::max)(album->num + 1, album->num + album->num / 2));
        auto* rows = static_cast<Array*>(save_record::AllocZeroed(cap, sizeof(Array)));
        if (!rows) {
            R::EngineFree(row.data);
            return -1;
        }
        if (album->num) {
            std::memcpy(rows, album->data, album->num * sizeof(Array));
        }
        void* old = album->data;
        album->data = rows;
        album->capacity = cap;
        if (old) {
            R::EngineFree(old);
        }
    }
    static_cast<Array*>(album->data)[album->num] = row;
    return album->num++;
}
UE_FACT_FN(checkPaper, "photo_print", L"prop_digcam_C", L"checkPaper", Declared);
UE_FACT_FN(loadImage, "photo_print", L"prop_photo_C", L"loadImage", Declared);
struct PendingPrint {
    CachedObjRef slot;
    int index = -1;
    Clock::time_point until{};
    std::vector<uint8_t> previous;
};
PendingPrint print;
SG::Verdict BeforePaper(const SG::Call&) {
    print = {};
    void* slot = Save();
    const Array* gallery = Album(slot, galleryField);
    const int i = gallery ? gallery->num - 1 : -1;
    const Array* old = Cell(Album(slot, physicalField), i);
    if (old && old->num && Copy(old, print.previous) && !Same(Cell(gallery, i), print.previous)) {
        print.slot.Set(slot);
        print.index = i;
        print.until = Clock::now() + std::chrono::seconds(1);
    }
    return SG::Verdict::Run;
}
SG::Verdict BeforeLoad(const SG::Call& c) {
    if (print.index < 0) {
        return SG::Verdict::Run;
    }
    void* slot = Save();
    if (!slot || print.slot.Get() != slot || Clock::now() > print.until) {
        print = {};
        return SG::Verdict::Run;
    }
    auto* index = static_cast<int*>(indexField.At(c.object));
    const auto* original = static_cast<const int*>(originalField.At(c.object));
    if (!index || !original || *index != print.index || *original != print.index) {
        return SG::Verdict::Run;
    }
    Array* album = Album(slot, physicalField);
    std::vector<uint8_t> incoming;
    if (!Copy(Cell(Album(slot, galleryField), print.index), incoming) ||
        !Same(Cell(album, print.index), incoming)) {
        return SG::Verdict::Run;
    }
    // The camera just replaced a prior physical print. Keep its original slot and localize the NEW actor
    // before native loadImage or inventory capture can observe its provisional numeric index.
    const int newIndex = Place(album, incoming, print.index);
    if (newIndex >= 0 && Write(static_cast<Array*>(album->data)[print.index], print.previous)) {
        *index = newIndex;
    }
    print = {};
    return SG::Verdict::Run;
}
} // namespace
bool IsPrint(void* a) {
    return a && R::ClassNameOf(a) == L"prop_photo_C";
}
int Index(void* a) {
    auto* p = static_cast<const int*>(indexField.At(a));
    return p ? *p : -1;
}
void ClearIndex(void* actor) {
    if (IsPrint(actor)) {
        if (auto* index = static_cast<int*>(indexField.At(actor))) {
            *index = -1;
        }
    }
}
bool Read(int i, std::vector<uint8_t>& out) {
    return Copy(Cell(Album(Save(), physicalField), i), out);
}
int Intern(const std::vector<uint8_t>& bytes) {
    return Place(Album(Save(), physicalField), bytes, -1);
}
bool Apply(void* actor, int i) {
    if (!IsPrint(actor) || !Cell(Album(Save(), physicalField), i)) {
        return false;
    }
    auto* field = static_cast<int*>(indexField.At(actor));
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(actor), L"loadImage");
    if (!field || !fn) {
        return false;
    }
    ParamFrame frame(fn);
    if (!frame.valid()) {
        return false;
    }
    *field = i;
    return Call(actor, frame);
}
bool ValidJpeg(const std::vector<uint8_t>& data) {
    if (data.size() < 4 || data.size() > kMaxBytes || data[0] != 255 || data[1] != 216 ||
        data[data.size() - 2] != 255 || data.back() != 217) {
        return false;
    }
    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(init) && init != RPC_E_CHANGED_MODE) {
        return false;
    }
    struct ComScope {
        bool uninit;
        ~ComScope() {
            if (uninit) {
                CoUninitialize();
            }
        }
    } scope{SUCCEEDED(init)};
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    GUID format{};
    UINT width = 0, height = 0, frames = 0;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateStream(&stream)) ||
        FAILED(
            stream->InitializeFromMemory(const_cast<BYTE*>(data.data()), static_cast<DWORD>(data.size()))) ||
        FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand,
                                                &decoder)) ||
        FAILED(decoder->GetContainerFormat(&format)) || format != GUID_ContainerFormatJpeg ||
        FAILED(decoder->GetFrameCount(&frames)) || frames != 1 || FAILED(decoder->GetFrame(0, &frame)) ||
        FAILED(frame->GetSize(&width, &height)) || width != 704 || height != 576) {
        return false;
    }
    std::vector<BYTE> pixels(width * height * 4);
    return SUCCEEDED(frame->CopyPixels(nullptr, width * 4, static_cast<UINT>(pixels.size()), pixels.data()));
}
void InstallPrintHooks() {
    static bool installed = false;
    if (!installed) {
        installed = SG::WatchName(checkPaper, 0x50484350, BeforePaper, nullptr) &&
                    SG::WatchName(loadImage, 0x50484c49, BeforeLoad, nullptr);
    }
}
void Reset() {
    print = {};
}
} // namespace ue_wrap::photo_print
