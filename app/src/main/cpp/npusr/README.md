# npusr: own NPU upscaler for the finished picture

Scaling mode "NPU" (9) of the Rust Wayland compositor. A small network (7 layers, 32 channels, INT8) sees the game's
picture and answers with the detail for twice the width and height; `winlator/npu_x2.frag` adds it to the bilinear
picture, then FSR's sharpening pass runs with the Sharpness slider.

- `npusr.c`: puts the picture size into the model file, builds and caches the NPU graph (`<data>/npusr`), runs it.
  Uses the graph loader of `neuralscale/layer/fsr4_qnn.c` (kinds 9/10 and Prelu added there for this).
- `tools/make_wpk.py`: trained network -> `assets/neuralscale/npusr.wpk`. `tools/npusr_test.c`: device test.
- `waylandrs/fx/src/npu.rs`: GPU step, NPU, GPU step inside one frame; SGSR HQ until the graph is ready or where
  the NPU cannot be used (HDR pictures too).

The network was trained by us on renders of AIO Graphics Test (raw 540p in, 4K averaged to 1080p out) and generated
pictures. No game pictures and nothing from other projects' weights.
