# Terms for the FrameIQ integration code

> **Draft for legal review.** This text has not been approved by counsel or the owner. It must not
> be treated as final until it is.

Applies to: `wasm/mediaqc/mediaqc.c`, `wasm/mediaqc/mediaqc_lib.js`, `build.sh` and the
documentation written by FrameIQ in this package (together, the "Integration Code").

Copyright (c) 2026 FrameIQ. All rights reserved except as granted below.

The Integration Code is linked with libraries licensed under the GNU Lesser General Public License
version 2.1 or later (FFmpeg). As required by section 6 of that licence, you may:

1. **Use, study and modify** the Integration Code for your own use;
2. **compile and link** it, modified or not, with the Library, modified or not, to produce your own
   version of the FrameIQ Media Engine, and use that version with FrameIQ;
3. **reverse engineer** the FrameIQ Media Engine, including the Integration Code, for debugging
   such modifications.

The FFmpeg libraries, libebur128 and the other third-party components remain under their own
licences (see `licenses/` and `NOTICE.md`). Nothing in these terms restricts the rights you have under
those licences.

THE INTEGRATION CODE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND. TO THE EXTENT PERMITTED BY
LAW, FRAMEIQ IS NOT LIABLE FOR ANY DAMAGES ARISING FROM ITS USE.

_Open question for the owner:_ alternatively, release the Integration Code under LGPL-2.1-or-later.
That is a simpler and more common arrangement, and a prerequisite for a fully open engine repository.
