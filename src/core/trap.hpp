#pragma once
// Shared trap (decision D13): the address given for every STUB entry point and, until implemented,
// for every REAL one. Reaching it means 1.12.2 took a path the export plan says it never takes.
extern "C" [[noreturn, gnu::visibility("hidden")]] void orionvk_trap();
