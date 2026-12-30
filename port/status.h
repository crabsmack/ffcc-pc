// port/status.h: the run's status record, one JSON object written to env FFCC_STATUS_JSON at exit
// (tools/port/run.py reads it). Any port code may add to it; the game never includes this.
//
//   set("rows", 483)                       a number            "rows": 483
//   set("exit_reason", "rows")             a string            "exit_reason": "rows"
//   push("unswapped_formats", "foo.pdt")   append to a list    "unswapped_formats": ["foo.pdt"]
//   count("stub_calls", "AXInit")          add to a map entry  "stub_calls": {"AXInit": 1}
//   put("options", "msaa", "4x")           a string map entry  "options": {"msaa": "4x"}
//
// Keys main.cpp sets: mem1_base, image_base, rows (game frames reached), exit_reason ("rows" |
// "exit" | "reset" | "refused_disc" | "crash"), refused_disc (0/1), exit_code. The stub file fills
// the map stub_calls; port/dm sets gcaddr_aborts and the list unswapped_formats; gx_array.cpp
// the map gx_array_unsized. flush() is called by atexit, by the port's exit paths (ExitProcess,
// exit, OSResetSystem's hook) and by the crash handler; it rewrites the whole file each time, so
// calling it more than once is safe. Thread-safe (one lock); flush is safe after a crash on another
// thread as long as that thread doesn't hold the lock.
#pragma once

namespace ffcc::status {
void set(const char* key, long long v);
void set(const char* key, const char* s);
void push(const char* list_key, const char* item);
void count(const char* map_key, const char* name, long long delta = 1);
void put(const char* map_key, const char* name, const char* value);
void flush();
}  // namespace ffcc::status
