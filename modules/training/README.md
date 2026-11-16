# Quantization-Aware Training

This package trains PyTorch models with PT2E Quantization-Aware Training (QAT),
exports quantized ONNX graphs in the QLinear form the standalone VTA compiler
consumes.
Supported architectures are LeNet5, VGG16, ResNet18, and GoogLeNet.

## Run the pipeline

Run commands from the repository root using the Pixi `training` environment.
For a short CPU run with LeNet5 and FashionMNIST:

```bash
pixi run -e training python -m modules.training.train \
  --config modules/training/configs/lenet5.yaml \
  --device cpu --epochs 1 --max-steps-per-epoch 3
```

The first run may download the dataset. Command-line options override the YAML
configuration. Use `--max-steps-per-epoch 0` for full epochs; the step limit
otherwise applies to both training and validation. Inspect available options:

```bash
pixi run -e training python -m modules.training.train --help
```

By default, outputs are written to `training_output/<model_name>/`:

| File | Content |
| --- | --- |
| `config.yaml` | Effective training configuration |
| `q_model_state_dict.pth` | Converted model state dictionary |
| `<model>_qdq.onnx` | ONNX graph with quantize/dequantize operations |
| `<model>_qlinear.onnx` | Graph converted to QLinear operators for the compiler |

`<model>` is the lowercased model name (`lenet5`, `vgg16`, ...).
`--skip-onnx-verify` skips output comparisons with ONNX Runtime.

## Running the exported model on VTA

Training stops at the QLinear ONNX. Compiling it, simulating it and checking
the result against ONNX Runtime is the Mill pipeline's job, and the end of a
training run logs the exact command:

```bash
pixi run ./mill -Dvta.onnx.file=training_output/LeNet5/lenet5_qlinear.onnx default.fsim
pixi run ./mill -Dvta.onnx.file=training_output/LeNet5/lenet5_qlinear.onnx default.vsim
pixi run ./mill -Dvta.onnx.file=training_output/LeNet5/lenet5_qlinear.onnx default.compareLayers
```

`compareLayers` checks every fsim layer, and the pre-rescale accumulators,
against the NumPy reference engine bit for bit.

The file's basename (`lenet5_qlinear`) is the model key of `run[...]`, so each
trained model keeps its own cached compile and simulator results. See
[`MILL.md`](../../MILL.md) for the other pipeline tasks (baremetal, board).

## Quantization configuration

[`prepare_qat_model`](quantization/pt2e_utils.py) exports the FP32 model with a
dynamic batch dimension, then prepares it with TorchAO PT2E and the ExecuTorch
XNNPACK quantizer:

```python
quantizer = XNNPACKQuantizer().set_global(
    get_symmetric_quantization_config(is_qat=True)
)
qat_model = prepare_qat_pt2e(exported_model, quantizer)
```

`is_qat=True` is required: the configuration helper defaults to PTQ observers.
Calling `prepare_qat_pt2e` alone does not select QAT fake quantization.
See the quantizer configuration section of the
[TorchAO PT2E QAT tutorial](https://docs.pytorch.org/ao/stable/pt2e_quantization/pt2e_quant_qat.html).

The current configuration uses static INT8 quantization:

| Tensor | Scheme | Integer range |
| --- | --- | --- |
| Activations | Per-tensor affine | `[-128, 127]` |
| Weights | Per-tensor symmetric | `[-127, 127]` |

Activation zero-points are not forced to zero. Fake quantization simulates
rounding and clipping while retaining floating-point training and gradients.
The backend uses moving-average observers through
`FusedMovingAvgObsFakeQuantize`. Batch sizes used for export must satisfy the
dynamic-shape constraints; the pipeline sets bounds from 1 to the configured
training batch size.

After ReLU, the affine observer normally calculates zero-point -128 because
its nonnegative real range is extended to include zero. The positive scale
still depends on the activation range. See the
[derivation and conversion conditions](onnx_utils/README.md#why-the-output-zero-point-is-normally--128-after-relu).

## Training and validation

[`train_model`](engine/trainer.py) manages observer updates separately from
the exported model's training/evaluation mode:

| Phase | Observer updates | Fake quantization |
| --- | --- | --- |
| Training | Enabled at the start of each training phase | Enabled |
| Validation | Disabled for the entire phase | Enabled |

Observers estimate the ranges used to determine scales and zero-points.
Validation therefore uses fixed quantization parameters and does not calibrate
the model on validation data. The next training phase re-enables updates.
PT2E's `move_exported_model_to_train` and `move_exported_model_to_eval` manage
exported training/evaluation behavior; evaluation mode alone does not disable
observers.

The trainer restores the best validation state when one is selected, including
the quantization buffers stored in the state dictionary.

The TorchAO tutorial also describes optionally freezing observers and BatchNorm
running statistics after selected epochs. This permanent training freeze is
not currently implemented. Adding it would require a schedule that prevents
the training phase from re-enabling observers after the freeze threshold.

## Conversion and numerical scope

After training, `convert_quantized_model` switches exported evaluation behavior
and calls `convert_pt2e`. The pipeline then exports the converted graph to ONNX
and converts QDQ patterns to QLinear operators.

See [ONNX QDQ-to-QLinear conversion](onnx_utils/README.md) for graph examples,
the INT8 input/output interface, numerical assumptions and executable checks.

XNNPACK provides the current quantization policy. It does not guarantee that
training simulates every VTA accumulator, rounding, or requantization detail.
The [quantized arithmetic contract](../../doc/QUANTIZED_ARITHMETIC_CONTRACT.md)
describes the compiler/runtime reference behavior and its validation limits.
Numerical equivalence across PyTorch, ONNX, NumPy, and VTA must be checked
separately; successful export alone does not establish it.

Models trained with the earlier configuration lacking `is_qat=True` need a new
training or fine-tuning run with fake quantization enabled before their results
can be interpreted as QAT results.

## Console output

The pipeline reports progress using `LEVEL [stage] message` logs, with an epoch
summary of training loss and training/validation accuracy. Progress bars appear
in interactive terminals only.

ONNX comparison reports the sample count, accuracies, output differences and
prediction agreement. These metrics are informational; no numerical acceptance
threshold is applied.

## Regression tests

```bash
pixi run ./mill modules.training.test            # every test in modules/training/tests
pixi run ./mill modules.training.test -k onnx    # extra arguments go to pytest
```

The command runs pytest in the `training` pixi env (the first run downloads
PyTorch). It is not part of `make tests`, which stays in the default env.

The checks cover enabled fake quantization, gradient propagation and optimizer
updates, conversion, and observer freezing/resumption over two epochs.
The verification checks also cover truncated and empty test datasets.
The ONNX conversion test checks artifact creation, not output equivalence.
The command passes `-p no:rerunfailures`, which allows these tests to run in
environments where that optional plugin's socket initialization is unavailable.
