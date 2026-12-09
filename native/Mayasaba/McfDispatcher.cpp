#include "McfDispatcher.h"

// The dispatcher's definitions are inline in McfDispatcher.h on purpose: the
// WinUI-independent native test target (native/tests/turn_orchestration_tests)
// compiles TurnOrchestrator.cpp but has no entry for this translation unit, so a
// header-only implementation is the only shape that lets the same code be
// linked and exercised there without editing that project file. This unit
// exists so the header is also compiled standalone in the application project,
// with its own set of warnings, and so the declared header/implementation pair
// is explicit rather than implied.

static_assert(sizeof(mayasaba::mcf::McfDispatcher) > 0,
              "McfDispatcher must be a complete type in the application project");
