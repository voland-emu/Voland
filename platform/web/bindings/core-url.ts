/**
 * Where the compiled C modules are served. A production build has them under
 * a name made from their contents (build-files.ts), so the page's JavaScript
 * can only get the core and the renderer it was built with (docs/DESIGN.md
 * §16). The dev server, and Node in the unit tests, have public/core as is.
 */

/* Set by build-files.ts; absent outside a production build. */
declare const __VOLAND_CORE_BASE__: string | undefined;

export const CORE_BASE_URL = typeof __VOLAND_CORE_BASE__ === "undefined" ? "/core/" : __VOLAND_CORE_BASE__;
