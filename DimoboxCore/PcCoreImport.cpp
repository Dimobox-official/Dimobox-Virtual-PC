#include "PcCoreImport.h"
#include <mutex>
#include <optional>
namespace
{
    std::mutex lock;
    std::function<void()> choose;
    std::optional<PcCoreImportResult> ready;
}
void PcCoreSetImportPicker(std::function<void()> picker) { std::lock_guard<std::mutex> guard(lock); choose = std::move(picker); }
bool PcCoreRequestImport()
{
    std::function<void()> picker;
    { std::lock_guard<std::mutex> guard(lock); ready.reset(); picker = choose; }
    if (!picker) return false;
    picker(); return true;
}
void PcCoreFinishImport(PcCoreImportResult result) { std::lock_guard<std::mutex> guard(lock); ready = std::move(result); }
bool PcCoreTakeImport(PcCoreImportResult& result)
{
    std::lock_guard<std::mutex> guard(lock);
    if (!ready) return false;
    result = std::move(*ready); ready.reset(); return true;
}
