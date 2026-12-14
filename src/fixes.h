// Fixes for bugs in the original game that have nothing to do with rendering.
//
// - wHud.dll overruns a 64-byte buffer when it builds the path of the prologue / credits text:
//   a long install path with a translated file name ("GermanPrologue.txt") crashes the intro.
#pragma once

namespace fixes {
void Install();  // once, at startup (needs ExeKnown())
}  // namespace fixes
