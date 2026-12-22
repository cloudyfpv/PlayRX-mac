// Where the CPU goes: each of the app's own threads registers a name ("slot 2 decode", "video to OBS") and the OS
// tells us how much processor time it has used (real CPU time, not a stopwatch around the work). The same name is
// given to the thread in the OS, so Task Manager (Details, with a thread view such as Process Explorer) and
// debuggers show it too.
//
//   perf::name_thread("slot 1 decode");  // on the thread itself; again to rename it (one thread, many jobs)
//   perf::json()                         // {"cores", "total", "threads": [{"name", "n", "cpu"}], "other"}
//
// cpu is % of ONE core over the last sample (~1 s); total is the whole process; other = total - every named
// thread (the USB library's threads, the window, ...). Threads that end are dropped.
#pragma once
#include <string>

namespace arx::perf {

void name_thread(const std::string &name);
std::string json();

}  // namespace arx::perf
