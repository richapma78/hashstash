#pragma once
// The command references of the two programs, as hs help and hshub help print
// them. They live in the library so the help pages (web/help.h) show the same
// text the programs print.
namespace hs {
const char* hs_usage();
const char* hshub_usage();
}  // namespace hs
