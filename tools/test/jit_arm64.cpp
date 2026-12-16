// Link to the exact libdimobox.so extracted from the tested APK.
#include "PcJitTest.h"

int main()
{
    constexpr int programs = 3000;
    int failures = PcJitRandomTest(programs, true);
    failures += PcJit64RandomTest(programs, true);
    failures += PcJit16RandomTest(programs, true);
    failures += PcJitCompatRandomTest(programs, true);
    return failures ? 1 : 0;
}
