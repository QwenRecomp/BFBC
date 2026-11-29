// bfbc - ReXGlue Recompiled Project
//
// The entry point. REX_TITLE_APP is the documented entry macro for a title app
// (refs/rexglue-sdk/win-amd64/include/rex/app/title_app.h): it builds the app, runs Init,
// LaunchTitle and Run, and returns the app's exit code from Shutdown. The generated image
// config has to be visible before bfbc_app.h, which names it in the constructor.

#include "generated/default/bfbc_init.h"

#include "bfbc_app.h"

REX_TITLE_APP(BfbcApp)
