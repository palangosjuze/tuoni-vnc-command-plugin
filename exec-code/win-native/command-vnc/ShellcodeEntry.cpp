#include "CommandEntry.h"

#include <windows.h>

// Donut declares an unmanaged parameter export as WINAPI/stdcall on x86.
// Keep this in a separate, non-packaged input DLL so Tuoni's NATIVE_LIB start
// export retains its required cdecl ABI.
extern "C" void WINAPI shellcode_start(void* argument)
{
    RunVncInvocation(static_cast<const char*>(argument));
}
