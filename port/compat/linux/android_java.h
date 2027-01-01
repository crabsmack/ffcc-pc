// port/compat/linux/android_java.h: the game's calls into Java (through SDL), made where Java can run them.
// The game's threads are fibers with stacks of their own. Java checks a thread's stack by its address: a call from any other
// stack fails with a StackOverflowError that stays pending, and the next call ends the app. So the game runs on a large stack
// of its own here, and every call it makes into Java, from whichever fiber, moves to the thread's own stack and back.
#pragma once

namespace ffcc::droid {
// Runs the game on the calling thread. FFCC_JAVA_STACK=0 (the check's control): on the thread's own stack, no call moved.
// log: the same, and every deeper call than before is logged too.
// Status java_calls: moved | foreign (made from another stack and not moved) | failed (logged where it happened, with Java's own
// text) | left_pending (its exception was still there at the next call: taken away then).
int java_run(int (*game)(int, char**), int argc, char** argv);
}  // namespace ffcc::droid
