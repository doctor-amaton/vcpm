// src/vcpm/test.hpp — the test organ: `vcpm test` and the colors
// easter egg.
#pragma once

namespace vcpm::cli {

// `vcpm test [arg]` — three shapes, one verb: bare (build all, run the
// "test" script), <file> (the file IS the manifest), <pattern> (build all,
// run only the matching test binaries).
int cmd_test(int argc, char** argv);

// `vcpm colors` — the favoriteColor palette, the easter egg's product data.
int cmd_colors(int argc, char** argv);

}  // namespace vcpm::cli
