#include "ExtendedMemory.h"


ExtendedMemory::ExtendedMemory()
    : pages(PageCount)
{

}



unsigned char ExtendedMemory::Read(unsigned int offset) const
{
    unsigned int index = offset / PageSize;

    if (index >= PageCount || !pages[index])
    {
        return 0;
    }

    return pages[index][offset % PageSize];
}



void ExtendedMemory::Write(
    unsigned int offset,
    unsigned char value
)
{
    unsigned int index = offset / PageSize;

    if (index >= PageCount)
    {
        return;
    }

    // страница создаётся нулевой (make_unique<T[]> инициализирует нулями)
    if (!pages[index])
    {
        pages[index] = std::make_unique<unsigned char[]>(PageSize);
    }

    pages[index][offset % PageSize] = value;
}



unsigned int ExtendedMemory::AllocatedPages() const
{
    unsigned int count = 0;

    for (const auto& page : pages)
    {
        if (page)
        {
            count++;
        }
    }

    return count;
}
