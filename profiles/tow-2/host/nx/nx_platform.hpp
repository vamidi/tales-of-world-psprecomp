#pragma once

namespace tow2::nx {

// Process-wide init that must run before anything else touches the services:
// SD folders, log redirection, applet exit lock.
void init();

// sdmc:/switch/tow2
const char *root_dir();

// Polls the applet lifecycle.  Returns false when the user asked to quit.
bool applet_alive();

// Flushes logs and leaves the process immediately.
[[noreturn]] void exit_now(int code);

} // namespace tow2::nx
