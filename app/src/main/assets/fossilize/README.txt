Fossilize (Valve, MIT) for Prepare shaders: libVkLayer_fossilize.so records a game's Vulkan pipelines while it
plays, fossilize-replay compiles them again with the game's driver before it starts.
Built by .github/workflows/build-fossilize.yml (NDK r27c, arm64-v8a) from https://github.com/ValveSoftware/Fossilize
at the commit in VERSION.txt, with the layer reading the FOSSILIZE_* environment variables on Android.
Same idea as DroidDeck's Prepare shaders (tools/fossilize), building on @Oldair13's work in Droid-Deck/DroidDeck#3043.
Licences: licenses/ (Fossilize, volk, RapidJSON, miniz).
