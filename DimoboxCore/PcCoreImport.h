#pragma once
#include <string>
#include <functional>
struct PcCoreImportResult { std::string path, name, error; };
void PcCoreSetImportPicker(std::function<void()> picker);
bool PcCoreRequestImport();
void PcCoreFinishImport(PcCoreImportResult result);
bool PcCoreTakeImport(PcCoreImportResult& result);
