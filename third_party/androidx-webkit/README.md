# AndroidX WebKit notices

The Android app resolves `androidx.webkit:webkit:1.10.0` from Google Maven with
transitive dependencies disabled. The runtime AAR includes the AndroidX support
library and Chromium's public support-library boundary classes. OGPlay only uses
its public API and does not call reflection or hidden framework APIs itself.

- `Apache-2.0.txt`: AndroidX license, upstream `androidx/androidx` LICENSE.txt.
- `Chromium-BSD.txt`: Chromium boundary license, Chromium 124 LICENSE.

Both texts are included in `data/credits.json` by `tools/credits.py`, restricted
to the Android host in the launcher's acknowledgements. No additional AndroidX
component is packaged.
