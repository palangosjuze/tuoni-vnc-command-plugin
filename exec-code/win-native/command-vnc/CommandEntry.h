#pragma once

// Shared implementation behind the loader-specific exports. It owns the full
// invocation and does not return until operation/reporting cleanup is complete.
void RunVncInvocation(const char* pipeName) noexcept;
