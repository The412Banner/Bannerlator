# npusr: own NPU upscaler for the finished picture

Scaling modes "NPU Smooth" (9) and "NPU Crisp" (10) of the Rust Wayland compositor. A small network (INT8, 32 channels;
14 layers, or 7 for Smooth on pictures from 640,000 pixels on) sees the game's
picture and answers with the detail for twice the width and height; `winlator/npu_x2.frag` adds it to the bilinear
picture, then FSR's sharpening pass runs with the Sharpness slider.

- `npusr.c`: puts the picture size into the model file, builds and caches the NPU graph (`<data>/npusr`), runs it.
  Uses the graph loader of `neuralscale/layer/fsr4_qnn.c` (kinds 9/10 and Prelu added there for this).
- `tools/make_wpk.py`: trained network -> `assets/neuralscale/npusr-*.wpk`. `tools/npusr_test.c`: device test.
- `waylandrs/fx/src/npu.rs`: GPU step, NPU, GPU step inside one frame; SGSR HQ until the graph is ready or where
  the NPU cannot be used (HDR pictures too).

The networks were trained by us on renders of AIO Graphics Test (raw 540p in, 4K averaged to 1080p out) and generated
pictures; Crisp against sharpened targets. No game pictures and nothing from other projects' weights.
