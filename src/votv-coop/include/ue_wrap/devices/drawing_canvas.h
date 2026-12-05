#pragma once

#include <cstdint>
#include <vector>

namespace ue_wrap::drawing_canvas {

bool IsBoard(void* prop);
bool IsCanvas(void* prop);

// The prop holding the native render target just closed by this blueprint call.
void* CompletedStroke(void* caller, void* function);
bool IsDrawing(void* prop);
bool AnyDrawing();
bool Capture(void* prop, std::vector<uint8_t>& png);
bool Apply(void* prop, const std::vector<uint8_t>& png);

// Native render-target pixels, shared with the cloaking panel. Game thread.
bool ReadRenderTargetPng(void* target, std::vector<uint8_t>& png);
bool WriteRenderTargetPng(void* owner, void* target, const std::vector<uint8_t>& png,
                          int32_t sourceWidth, int32_t sourceHeight);
bool CopyRenderTarget(void* owner, void* destination, void* source);

bool PreparePaper(void* prop);
bool OpenPaper(void* prop, void* pencil);

}  // namespace ue_wrap::drawing_canvas
