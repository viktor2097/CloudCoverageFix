# Oblivion Remastered Cloud Coverage Fix

Fixes flickering clouds and sunlight by preventing division by zero in the cloud and shadow shaders. One cloud layer can be empty even when the other fills the sky.

Choose one version.

- [Extended 1.1.0](https://github.com/viktor2097/CloudCoverageFix/releases/tag/v1.1.0) covers 82 known shader variants, including the ones used by vanilla and Ultra+.
- [Vanilla 1.0.1](https://github.com/viktor2097/CloudCoverageFix/releases/tag/v1.0.1) covers the original two shaders.

Install [ReShade with full add-on support](https://reshade.me/). With the game closed, extract `CloudCoverageFix.addon64` from the release ZIP to `OblivionRemastered\Binaries\Win64`, replacing any previous version.

Toggle the fix in **ReShade → Add-ons → Oblivion Cloud Coverage Fix → Apply cloud fix**.

The shader fix was written with AI.

[MIT license](LICENSE). If you reuse the fix, credit to viktor2097 is appreciated.
