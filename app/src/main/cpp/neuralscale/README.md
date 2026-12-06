# NeuralScale in-game upscaler (native parts)

Ported from [michaelisomer-cyber/Winlator-NeuralScale](https://github.com/michaelisomer-cyber/Winlator-NeuralScale)
release `v6`, commit `6d102e3386093368311ae5a1592a44b04d535591`, by michaelisomer-cyber. That project is a fork of
[StevenMXZ/Winlator-Ludashi](https://github.com/StevenMXZ/Winlator-Ludashi) and is licensed under the GPL-3.0
(its `LICENSE`), the licence of this repository as well.

| Folder | Upstream path at v6 | State |
| --- | --- | --- |
| `layer/` | `app/src/main/cpp/fsr4npu/` | Android Vulkan layer `VK_LAYER_WINLATOR_fsr4_npu` (`libVkLayer_winlator_fsr4_npu.so`) |
| `bridges/` | `app/src/main/cpp/fsr4npu_win/` | Windows x86-64 DLLs standing in for the game's DLSS / FidelityFX / FSR 2-3 / XeSS libraries |

The layer, its library name and its `WINLATOR_FSR4_*` environment variables keep the upstream names so later
NeuralScale releases merge with little work. Files changed here after the import say so in the commit that changed
them; `git log -- app/src/main/cpp/neuralscale` lists every change against the upstream copy.

The DroidDeck port of NeuralScale r5 (Droid-Deck/DroidDeck branch `feat/neural-upscaler`) is the source of the
fixes ported on top of v6.
