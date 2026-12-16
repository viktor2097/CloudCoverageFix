# Oblivion Remastered Cloud Coverage Fix

Fixes flickering clouds and sunlight. One of the game’s two cloud layers can be empty even when the sky looks cloudy. The fix prevents the cloud and shadow shaders from dividing by zero in that layer.

Install [ReShade with full add-on support](https://reshade.me/) and copy `CloudCoverageFix.addon64` to `OblivionRemastered\Binaries\Win64`.

To compare in game, expand **ReShade → Add-ons → Oblivion Cloud Coverage Fix** and toggle **Apply cloud fix**.

The shader fix was written with AI.
