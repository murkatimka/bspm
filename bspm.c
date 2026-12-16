#include <CoreFoundation/CoreFoundation.h>

#include "ax.h"

int main(void)
{
    if (!ax_check_permissions()) {
        return 1;
    }

    CFRunLoopRun();
    return 0;
}
