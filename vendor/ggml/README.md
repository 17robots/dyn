# ggml

`vendor/ggml` binds a focused subset of [ggml](https://github.com/ggml-org/ggml)
(MIT license, Copyright (c) 2023-2026 The ggml authors), the tensor library
under llama.cpp, for CPU inference from GGUF models. The provider is not
bundled: `providers.json` pins v1.1.1 (revision
`bb877c0c51f38c52ee2d5e41d58e3d0c20f3fed4`), and

```sh
VENDOR_PACKAGES=ggml just vendor-libs
```

builds it CPU-only (`GGML_NATIVE=OFF`, no OpenMP) into
`build/vendor-deps/install` with its license under
`share/dyn-vendor-licenses/ggml`. Ship `libggml.so`, `libggml-base.so`,
`libggml-cpu.so` and that notice with a program that uses it.

The binding calls ggml's C API directly; it duplicates no ggml structure
except the two small parameter records passed by value (`ggml_init_params`,
`gguf_init_params`). ggml owns every context and tensor: free a context
(`ggml.free`) or close a model (`ggml.close`) and its tensors are gone.
`tests/vendor-ggml.py` writes a tiny GGUF model in Python, loads it, runs a
two-layer perceptron with relu and softmax and compares the result with the
same network computed in Python.
