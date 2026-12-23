#pragma once

namespace mhf {

// Names the calling thread, for profilers, debuggers and crash dumps. At most 15 characters (Linux).
void set_thread_name(const char *name);

} // namespace mhf
