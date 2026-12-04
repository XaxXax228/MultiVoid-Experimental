#pragma once
#include <cstdint>
#include <vector>
namespace ue_wrap::photo_print {
bool IsPrint(void* actor);
int Index(void* actor);
void ClearIndex(void* actor);
bool Apply(void* actor,int index);
bool Read(int index,std::vector<uint8_t>& out);
bool ValidJpeg(const std::vector<uint8_t>& jpeg);
int Intern(const std::vector<uint8_t>& jpeg);
void InstallPrintHooks();
void Reset();
}

