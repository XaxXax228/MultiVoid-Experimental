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

bool PreparePaper(void* prop);
bool OpenPaper(void* prop, void* pencil);

}  // namespace ue_wrap::drawing_canvas
