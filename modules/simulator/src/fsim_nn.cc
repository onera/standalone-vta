/***************************
    PRE-PROCESSOR DIRECTIVES
****************************/
#include "../include/fsim_layer.h" // dtypes, LayerContext, shared load/free/profiler helpers
#include "../include/fsim_options.h"
#include <cstdint>

/********************
    FSIM_NN
*********************/

namespace {

/* Convert an activation between the two layouts.

   Every operator in this file works on the block-tiled form; a direct
   convolution reads and writes the flat one. Rather than propagate a layout
   through the graph, fsim keeps block-tiled as the canonical inter-layer form
   and converts at each direct convolution's two boundaries. That is more
   copying than the board does - the baremetal plan skips the conversion
   between adjacent direct convolutions - but a relayout is a lossless
   permutation, so both produce the same values, and this keeps the reference
   free of layout bookkeeping.

   The blocked side pads the row count out to whole row-blocks; the flat side
   is dense. Sizes therefore differ whenever rows is not a block multiple. */
template <typename T>
std::vector<T> relayout_activation(const std::vector<T> &src, int rows,
                                   int n_ch, int block, bool to_flat) {
  if (rows <= 0 || n_ch <= 0 || block <= 0)
    return src;
  const int cblk = (n_ch + block - 1) / block;
  const int rblk = (rows + block - 1) / block;
  const std::size_t n_flat = (std::size_t)rows * n_ch;
  const std::size_t n_blocked = (std::size_t)rblk * block * cblk * block;

  std::vector<T> dst(to_flat ? n_flat : n_blocked, T(0));
  for (int r = 0; r < rows; ++r)
    for (int c = 0; c < n_ch; ++c) {
      const std::size_t flat = (std::size_t)r * n_ch + c;
      const std::size_t blocked =
          ((std::size_t)(r / block) * cblk + c / block) * (std::size_t)block *
              block +
          (std::size_t)(r % block) * block + (c % block);
      const std::size_t from = to_flat ? blocked : flat;
      const std::size_t to = to_flat ? flat : blocked;
      if (from < src.size() && to < dst.size())
        dst[to] = src[from];
    }
  return dst;
}

} // namespace

int run_nn(const FsimOptions &opts) {
  // Variable to print results
  bool doPrint = false;

  // Define the current location
  std::filesystem::path currentPath = std::filesystem::current_path();

  auto construct_path = [&](const std::string &filename) {
    return compiler_output_path(currentPath, filename);
  };
  auto construct_sim_output_path = [&](const std::string &filename) {
    return sim_output_path(currentPath, filename);
  };
  auto construct_reference_path = [&](const std::string &filename) {
    return reference_output_path(currentPath, filename);
  };
  // Simulator results (final_output*.bin) always go to the simulator output
  // dir, never the compiler dir or the reference dir. --output overrides the
  // base; default is simulators_output.
  auto construct_output_path = construct_sim_output_path;

  // 0. DEFINE GLOBAL FILE PATHES
  // ----------------------------
  // Layer name with base info
  std::string fileLayerNamePath = construct_path("layers_name.csv");
  CsvMap layers_name_map = load_csv_to_map(fileLayerNamePath);

  // Dependency file
  std::string fileDependencyPath = construct_path("dependency.csv");
  CsvMap dependency_map = load_csv_to_map(fileDependencyPath);

  // Pad fill of the layers whose input zero point was folded (optional file)
  std::string filePadValuesPath = construct_path("pad_values.csv");
  CsvMap pad_values_map;
  if (std::ifstream(filePadValuesPath).good())
    pad_values_map = load_csv_to_map(filePadValuesPath);

  // Input file
  std::string fileInputNNPath = construct_reference_path("input_nn.bin");

  // Output file
  std::string fileFinalOutputPath = construct_output_path("final_output.bin");
#ifdef VERILATOR_BUILD_ENABLED
  if (g_use_verilator) {
    fileFinalOutputPath = construct_output_path("final_output_rtl.bin");
  }
#endif

  // Make sure the output dir exists (a custom --output DIR may be fresh). The
  // per-layer dumps and traces below target the same dir.
  {
    std::error_code ec;
    std::filesystem::create_directories(
        std::filesystem::path(fileFinalOutputPath).parent_path(), ec);
  }

  // 1. GET NUMBER OF LAYERS AND THE DEBUG FLAG
  // ------------------------------------------
  // Get the number of steps / nodes
  int nb_steps = strToInt(get_csv_value(dependency_map, "nb_steps", 1));

  // Get the number of VTA IRs
  int nb_vta_ir = strToInt(get_csv_value(layers_name_map, "nb_vta_ir", 1));

  // Get the debug flag (print option)
  std::string debug_str = get_csv_value(layers_name_map, "nb_vta_ir", 2);
  bool debug = (debug_str == "True");

  if (debug)
    printf("\n\nThere are %d steps, %d are executed by the VTA! \n", nb_steps,
           nb_vta_ir);

  // Map to store layers by name
  std::unordered_map<std::string, LayerContext> layers_map;
  layers_map.reserve(nb_steps); // Each node has a map

  // List to keep the default load order
  std::vector<std::string> loaded_layer_names;
  loaded_layer_names.reserve(nb_vta_ir); // Only VTA nodes

  // Per-layer dumps: raw activation input fed to the VTA and the raw
  // (pre-rescale) VTA output, written to simulators_output/. Toggled by
  // --dump-layers (parsed in fsim_main.cc).
  const bool dump_layers = opts.dump_layers;

  // 2. LOAD AND ALLOCATE ALL LAYERS
  // -------------------------------
  int block_size;
  for (int i = 0; i < nb_vta_ir; ++i) {
    LayerContext ctx;
    ctx.id = i;
    ctx.suffix = get_csv_value(layers_name_map, std::to_string(i), 1);

    if (debug)
      printf("\n--- Loading Layer %d (Suffix: %s) ---\n", i,
             ctx.suffix.c_str());

    // Load + allocate this layer's buffers (shared with single-layer mode).
    // The NN path leaves inpA empty here - it is filled later via the chaining
    // step - and allocates/copies every buffer unconditionally.
    load_and_allocate_layer(ctx, currentPath, block_size,
                            /*load_input=*/false, /*guard_empty=*/false);

    // Stock in the map, keep the load order.
    layers_map[ctx.suffix] = ctx;
    loaded_layer_names.push_back(ctx.suffix);
  }

  // H. READ THE INPUT
  // ---
  std::vector<int8_t> input_nn = read_binary_file<int8_t>(fileInputNNPath);

  // Get the information about the input
  int input_nn_height = strToInt(get_csv_value(dependency_map, "image", 1));
  int input_nn_width = strToInt(get_csv_value(dependency_map, "image", 2));

  // Format the input
  input_nn = data_formatting(input_nn, input_nn_height, input_nn_width,
                             block_size, true);

  // 3. PROFILER SETUP
  // -----------------
  // Functional backend only; returns null handles under the verilated backend.
  ProfilerHandles prof = setup_profiler();
  if (!g_use_verilator && !prof.clear)
    return -1;

  // 4. DEFINE THE EXECUTION ORDER AND LAYER INFO
  // --------------------------------------------

  // Define the execution order
  std::vector<std::string> execution_order;
  execution_order.reserve(nb_steps);

  for (int i = 0; i < nb_steps; ++i) {
    // Get the name
    std::string layer_to_execute =
        get_csv_value(dependency_map, std::to_string(i), 2);

    // CHECK: Does this layer exist in the map?
    if (layers_map.find(layer_to_execute) == layers_map.end()) {
      // Create a new node
      LayerContext ctx;

      // Set basic info
      ctx.id = i;
      ctx.suffix = layer_to_execute;

      // Insert into the map
      layers_map[layer_to_execute] = ctx;

      if (debug)
        printf("   -> Auto-created context for CPU layer: %s\n",
               layer_to_execute.c_str());
    }

    // Add to the execution order
    execution_order.push_back(layer_to_execute);
  }

  // 5. EXECUTE ALL LAYERS (in execution_order)
  // ---------------------
  // Allocate the VTA device
  VTADeviceHandle vta_device = VTADeviceAlloc();

  // Iterate over the execution order
  for (const std::string &layer_name : execution_order) {
    // Check that the layer exists
    if (layers_map.find(layer_name) == layers_map.end()) {
      std::cerr << "ERROR: Layer " << layer_name << " not found!" << std::endl;
      continue;
    }

    // A. GET THE CURRENT LAYER TO EXECUTE
    // ---
    // The layer to execute
    LayerContext &ctx = layers_map[layer_name];

    if (debug)
      printf("\n--- Executing Layer: %s (ID: %d) --- \n", ctx.suffix.c_str(),
             ctx.id);

    // B. GET THE LAYER INFORMATION
    // ---
    // Processor
    std::string processor =
        get_csv_value(dependency_map, ctx.suffix.c_str(), 1);
    // Reshape
    std::string reshape_info =
        get_csv_value(dependency_map, ctx.suffix.c_str(), 2);

    if (debug)
      printf("\t On %s with reshape %s \n", processor.c_str(),
             reshape_info.c_str());

    // Offsets (A, B, C)
    int offsetA =
        strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 3));
    int offsetB =
        strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 5));
    int offsetU =
        strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 7));
    int offsetV =
        strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 9));
    int offsetC =
        strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 25));

    // Scale (A, B, C)
    float scaleA =
        strToFloat(get_csv_value(dependency_map, ctx.suffix.c_str(), 4));
    float scaleB =
        strToFloat(get_csv_value(dependency_map, ctx.suffix.c_str(), 6));
    float scaleU =
        strToFloat(get_csv_value(dependency_map, ctx.suffix.c_str(), 8));
    float scaleV =
        strToFloat(get_csv_value(dependency_map, ctx.suffix.c_str(), 10));
    float scaleC =
        strToFloat(get_csv_value(dependency_map, ctx.suffix.c_str(), 26));
    // Rescaling factor (Sa*Sb/Sc)
    float scale =
        strToFloat(get_csv_value(dependency_map, ctx.suffix.c_str(), 27));

    // INPUT tensor shape
    int tensor_channel =
        strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 11));
    int tensor_height =
        strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 12));
    int tensor_width =
        strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 13));

    // OUTPUT tensor shape
    int out_tensor_channel =
        strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 22));
    int out_tensor_height =
        strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 23));
    int out_tensor_width =
        strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 24));

    // Kernel
    int kh = strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 14));
    int kw = strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 15));

    // Stride
    int sh = strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 16));
    int sw = strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 17));

    // Padding
    int p0 = strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 18));
    int p1 = strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 19));
    int p2 = strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 20));
    int p3 = strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 21));

    // Value of a spatially padded input position: the zero point once it is
    // folded into the bias, else 0.
    const std::string padValueStr =
        get_csv_value(pad_values_map, ctx.suffix.c_str(), 1);
    int padValueA = padValueStr.empty() ? 0 : strToInt(padValueStr);

    // Nb of inputs
    int nb_inp =
        strToInt(get_csv_value(dependency_map, ctx.suffix.c_str(), 29));

    if (debug)
      printf("\t %d inputs: ", nb_inp);

    if (nb_inp < 1 || nb_inp > 4) {
      std::cerr << "ERROR: Too many inputs for layer " << ctx.suffix
                << std::endl;
      return EXIT_FAILURE;
    }

    // Inputs
    // ---
    std::string name_dep, name_dep2, name_dep3, name_dep4;

    name_dep = get_csv_value(dependency_map, ctx.suffix.c_str(), 30);
    if (debug)
      printf("%s", name_dep.c_str());
    if (nb_inp == 2) {
      name_dep2 = get_csv_value(dependency_map, ctx.suffix.c_str(), 31);
      if (debug)
        printf(", %s", name_dep2.c_str());
    } else if (nb_inp == 3) {
      name_dep2 = get_csv_value(dependency_map, ctx.suffix.c_str(), 31);
      if (debug)
        printf(", %s", name_dep2.c_str());
      name_dep3 = get_csv_value(dependency_map, ctx.suffix.c_str(), 32);
      if (debug)
        printf(", %s", name_dep3.c_str());
    } else if (nb_inp == 4) {
      name_dep2 = get_csv_value(dependency_map, ctx.suffix.c_str(), 31);
      if (debug)
        printf(", %s", name_dep2.c_str());
      name_dep3 = get_csv_value(dependency_map, ctx.suffix.c_str(), 32);
      if (debug)
        printf(", %s", name_dep3.c_str());
      name_dep4 = get_csv_value(dependency_map, ctx.suffix.c_str(), 33);
      if (debug)
        printf(", %s", name_dep4.c_str());
    }
    if (debug)
      printf("\n");

    // C. RE-ORGANISE THE DATA
    // ---
    // Perform chaining and data reorganisation
    if (processor == "vta" && reshape_info == "int32") {
      // If there is a single input
      if (nb_inp == 1) {
        // Get the previous layer
        std::vector<int8_t> dep_out;
        if (name_dep == "image") {
          dep_out = input_nn;
        } else {
          LayerContext &dep_ctx = layers_map[name_dep];
          dep_out = dep_ctx.res;
        }

        // Rescale
        std::vector<acc_dtype> reshaped_dep =
            convert_vector_type<acc_dtype>(dep_out);

        // Offset
        if (offsetA != 0) {
          reshaped_dep = subtract_offset(reshaped_dep, offsetA);
        }
        // Check if any padding is required (p0=Top, p1=Left, p2=Bottom,
        // p3=Right)
        if (p0 > 0 || p1 > 0 || p2 > 0 || p3 > 0) {
          if (debug)
            printf("\t -> Applying int32 padding: T=%d, L=%d, B=%d, R=%d\n", p0,
                   p1, p2, p3);

          reshaped_dep = pad_matrix(reshaped_dep,     // input_data
                                    tensor_channel,   // tensor_channel
                                    tensor_height,    // tensor_height
                                    tensor_width,     // tensor_width
                                    block_size,       // block_size
                                    {p0, p1, p2, p3}, // padding_vec
                                    -128              // pad_value
          );
        }

        // Chain
        ctx.accX = reshaped_dep;

        // Write the vector in memory
        if (ctx.mem_accX != nullptr)
          VTAMemCopyFromHost(ctx.mem_accX, ctx.accX.data(),
                             ctx.accX.size() * sizeof(acc_dtype));
      }

      // There are two inputs
      else if (nb_inp == 2) {
        // Get the previous layers
        LayerContext &dep_ctx = layers_map[name_dep];
        std::vector<int8_t> dep_out = dep_ctx.res;

        LayerContext &dep2_ctx = layers_map[name_dep2];
        std::vector<int8_t> dep2_out = dep2_ctx.res;

        // Convert in int 32
        std::vector<acc_dtype> reshaped_dep1 =
            convert_vector_type<acc_dtype>(dep_out);
        std::vector<acc_dtype> reshaped_dep2 =
            convert_vector_type<acc_dtype>(dep2_out);

        // Offset
        if (offsetA != 0) {
          reshaped_dep1 = subtract_offset(reshaped_dep1, offsetA);
        }

        if (offsetB != 0) {
          reshaped_dep2 = subtract_offset(reshaped_dep2, offsetB);
        }

        // PAD
        if (p0 > 0 || p1 > 0 || p2 > 0 || p3 > 0) {
          if (debug)
            printf("\t -> Applying int32 padding: T=%d, L=%d, B=%d, R=%d\n", p0,
                   p1, p2, p3);

          reshaped_dep1 = pad_matrix(reshaped_dep1,    // input_data
                                     tensor_channel,   // tensor_channel
                                     tensor_height,    // tensor_height
                                     tensor_width,     // tensor_width
                                     block_size,       // block_size
                                     {p0, p1, p2, p3}, // padding_vec
                                     -128              // pad_value
          );

          reshaped_dep2 = pad_matrix(reshaped_dep2,    // input_data
                                     tensor_channel,   // tensor_channel
                                     tensor_height,    // tensor_height
                                     tensor_width,     // tensor_width
                                     block_size,       // block_size
                                     {p0, p1, p2, p3}, // padding_vec
                                     -128              // pad_value
          );
        }

        // Chain
        ctx.accX = reshaped_dep1;
        ctx.accY = reshaped_dep2;

        // Write the vector in memory
        if (ctx.mem_accX != nullptr)
          VTAMemCopyFromHost(ctx.mem_accX, ctx.accX.data(),
                             ctx.accX.size() * sizeof(acc_dtype));
        if (ctx.mem_accY != nullptr)
          VTAMemCopyFromHost(ctx.mem_accY, ctx.accY.data(),
                             ctx.accY.size() * sizeof(acc_dtype));
      }
    }

    else if (reshape_info == "direct") {
      // Direct convolution: no CPU pass between the producer and this layer at
      // all. The producer wrote its output in the flat spatial layout this
      // layer consumes, with the same shape (its oH*oW x OC_pad is this
      // layer's H*W x C_pad), so the only work is widening to the input type
      // and removing the zero point. The spatial padding this layer needs is
      // added by the LOAD's pad fields, not materialised here - which is the
      // whole point of the lowering.
      std::vector<int8_t> dep_out;
      if (name_dep == "image") {
        dep_out = input_nn;
      } else {
        LayerContext &dep_ctx = layers_map[name_dep];
        dep_out = dep_ctx.res;
      }

      /* The producer stored block-tiled, this layer reads flat. Adjacent
         direct convolutions make this a round trip, which is wasteful but
         exact; only the board's plan bothers to elide it. */
      const int in_ch_pad =
          ((tensor_channel + block_size - 1) / block_size) * block_size;
      dep_out = relayout_activation(dep_out, tensor_height * tensor_width,
                                    in_ch_pad, block_size, /*to_flat=*/true);

      ctx.inpA = subtract_offset(convert_vector_type<inp_dtype>(dep_out),
                                 static_cast<inp_dtype>(offsetA));

      VTAMemCopyFromHost(ctx.mem_inpA, ctx.inpA.data(),
                         ctx.inpA.size() * sizeof(inp_dtype));
    }

    else if (reshape_info == "im2row") {
      // Get the previous layers
      std::vector<int8_t> dep_out;
      if (name_dep == "image") {
        dep_out = input_nn;
      } else {
        LayerContext &dep_ctx = layers_map[name_dep];
        dep_out = dep_ctx.res;
      }

      // Rescale
      std::vector<inp_dtype> rescaled_dep =
          convert_vector_type<inp_dtype>(dep_out);

      // Reshape
      ctx.inpA = reshape(rescaled_dep,     // prev_vector
                         block_size,       // block_size
                         1,                // batch_size
                         tensor_channel,   // tensor_channel
                         tensor_height,    // tensor_height
                         tensor_width,     // tensor_width
                         {kh, kw},         // kernel_size (pair)
                         sh,               // stride_h
                         {p0, p1, p2, p3}, // padding (vector)
                         true,             // isSquare
                         offsetA,          // offset
                         sw,               // stride_w
                         padValueA         // spatial pad fill
      );

      // Copy the data
      VTAMemCopyFromHost(ctx.mem_inpA, ctx.inpA.data(),
                         ctx.inpA.size() * sizeof(inp_dtype));
    }

    // D. EXECUTE THE VTA OR THE CPU
    // ---
    if (processor == "vta") {
      // Dump the raw activation fed to the VTA, just before it runs. Picks the
      // buffer that section C wrote to device memory for this reshape path.
      if (dump_layers) {
        const std::string in_path =
            construct_sim_output_path("input" + ctx.suffix + ".bin");
        if (reshape_info == "im2row" || reshape_info == "direct") {
          write_binary_file(in_path, ctx.inpA);
        } else if (reshape_info == "int32") {
          write_binary_file(in_path, ctx.accX);
          if (!ctx.accY.empty())
            write_binary_file(
                construct_sim_output_path("input" + ctx.suffix + "_Y.bin"),
                ctx.accY);
        } else if (!ctx.inpA.empty()) {
          write_binary_file(in_path, ctx.inpA);
        } else {
          write_binary_file(in_path, ctx.accX);
        }
      }
      // Per-layer trace: update trace_file before Run() reads it (verilated
      // backend only; no-op otherwise).
      update_trace_file(currentPath, ctx.suffix);

      // Execute the layer
      int flag =
          VTADeviceRun(vta_device, ctx.phy_add_insn, ctx.insn_buffer.size(), 0);

      // Check the execution was successful
      if (flag != 0) {
        std::cerr << "ERROR: Execution failed at layer " << ctx.suffix
                  << std::endl;
        VTADeviceFree(vta_device);
        return EXIT_FAILURE;
      }

      // Copy Result Back
      VTAMemCopyToHost(ctx.outC.data(), ctx.mem_outC,
                       ctx.outC.size() * sizeof(out_dtype));

      // Dump the raw VTA output (block-formatted device bytes), before the
      // rescaling in step E - matches the FPGA's out DRAM region.
      if (dump_layers)
        write_binary_file(
            construct_sim_output_path("output" + ctx.suffix + ".bin"),
            ctx.outC);
    }
    // ELSE CPU OPERATIONS
    else if (processor == "qadd") {
      if (debug)
        printf("\t -> Processing QAdd (CPU)\n");

      // Define the layers
      LayerContext &dep_ctx = layers_map[name_dep];
      LayerContext &dep2_ctx = layers_map[name_dep2];

      // Get the previous layers
      std::vector<out_dtype> dep_out =
          convert_vector_type<out_dtype>(dep_ctx.res);
      std::vector<out_dtype> dep2_out =
          convert_vector_type<out_dtype>(dep2_ctx.res);

      // Define the shape
      std::vector<int> shape = {1, tensor_channel, tensor_height, tensor_width};

      // Perform the addition
      ctx.outC = qlinear_add<out_dtype>(dep_out, dep2_out, shape, shape, scaleA,
                                        offsetA, scaleB, offsetB, scaleC,
                                        offsetC, block_size);

      // Fix scale to 1.0 and offset to 0 (already applied in qlinear_add)
      scale = 1.0;
      offsetC = 0;
    }
    // CONCATENATION
    else if (processor == "concat") {
      // Define the layers
      LayerContext &dep_ctx = layers_map[name_dep];
      LayerContext &dep2_ctx = layers_map[name_dep2];
      LayerContext &dep3_ctx = layers_map[name_dep3];
      LayerContext &dep4_ctx = layers_map[name_dep4];

      // Get the previous layers
      std::vector<out_dtype> dep_out, dep2_out, dep3_out, dep4_out;

      // The variables
      std::vector<std::vector<out_dtype>> concat_inp;
      std::vector<std::vector<int>> concat_shapes;
      std::vector<float> concat_scales;
      std::vector<int32_t> concat_zps;

      // Get the previous layers
      dep_out = convert_vector_type<out_dtype>(dep_ctx.res);
      dep2_out = convert_vector_type<out_dtype>(dep2_ctx.res);
      if (nb_inp == 2) {
        concat_inp = {dep_out, dep2_out};
        concat_scales = {scaleA, scaleB};
        concat_zps = {offsetA, offsetB};
      } else if (nb_inp == 3) {
        dep3_out = convert_vector_type<out_dtype>(dep3_ctx.res);

        concat_inp = {dep_out, dep2_out, dep3_out};
        concat_scales = {scaleA, scaleB, scaleU};
        concat_zps = {offsetA, offsetB, offsetU};
      } else if (nb_inp == 4) {
        dep3_out = convert_vector_type<out_dtype>(dep3_ctx.res);
        dep4_out = convert_vector_type<out_dtype>(dep4_ctx.res);

        concat_inp = {dep_out, dep2_out, dep3_out, dep4_out};
        concat_scales = {scaleA, scaleB, scaleU, scaleV};
        concat_zps = {offsetA, offsetB, offsetU, offsetV};
      }

      // Each producer records its own output shape. Inception branches share
      // N/H/W but can have different C; the concat row describes input A only.
      const std::vector<std::string> parents = {name_dep, name_dep2, name_dep3,
                                                name_dep4};
      for (int parent = 0; parent < nb_inp; ++parent) {
        const auto &name = parents[parent];
        concat_shapes.push_back(
            {1, strToInt(get_csv_value(dependency_map, name.c_str(), 22)),
             strToInt(get_csv_value(dependency_map, name.c_str(), 23)),
             strToInt(get_csv_value(dependency_map, name.c_str(), 24))});
      }

      // Perform the concatenation
      ctx.outC = qlinear_concat<out_dtype>(concat_inp,    // Inputs
                                           concat_shapes, // Shapes
                                           concat_scales, // input_scales
                                           concat_zps,    // input_zps
                                           scaleC,        // output_scale
                                           offsetC,       // output_zp
                                           1,             // axis
                                           block_size     // block_size
      );

      // Fix scale to 1.0
      scale = 1.0;
      offsetC = 0;
    }
    // DEQUANTISE
    else if (processor == "dequant") {
      if (debug)
        printf("\t -> Processing DequantizeLinear (CPU)\n");

      // Get the previous layer
      std::vector<int8_t> dep_out;
      if (name_dep == "image") {
        dep_out = input_nn;
      } else {
        LayerContext &dep_ctx = layers_map[name_dep];
        dep_out = dep_ctx.res;
      }

      // Rescale
      std::vector<inp_dtype> rescaled_dep =
          convert_vector_type<inp_dtype>(dep_out);

      // Dequantise
      std::vector<float> float_res =
          dequantize_linear(rescaled_dep, scaleA, offsetA);

      // Save the result
      ctx.value = float_res;

    }
    // QUANTISE
    else if (processor == "quant") {
      if (debug)
        printf("\t -> Processing QuantizeLinear (CPU)\n");

      // Define the layers
      LayerContext &dep_ctx = layers_map[name_dep];

      // Get the previou layer
      std::vector<float> float_res = dep_ctx.value;

      // Quantise (returns int32, convert to out_dtype which may be int8)
      ctx.outC = convert_vector_type<out_dtype>(
          quantize_linear(float_res, scaleA, offsetA));

      // Fix scale to 1.0
      scale = 1.0;
      offsetC = 0;

    }
    // CONVTRANSPOSE
    else if (processor == "convtranspose") {
      if (debug)
        printf("\t -> Processing ConvTranspose (CPU)\n");

      // Get the binaries
      std::string fileCTWgtPath =
          construct_path("weight" + ctx.suffix + ".bin");
      std::string fileCTAccPath =
          construct_path("accumulator" + ctx.suffix + ".bin");

      // Read
      std::vector<float> CTwgt = read_binary_file<float>(fileCTWgtPath);
      std::vector<float> CTacc = read_binary_file<float>(fileCTAccPath);

      // Define the layers
      LayerContext &dep_ctx = layers_map[name_dep];

      // Get the previou layer
      std::vector<float> float_dep_out = dep_ctx.value;

      // ConvTranspose
      // Inputs: Vector -> Reconstruct Tensor (using input dims) -> Conv ->
      // Flatten
      std::vector<float> float_res =
          conv_transpose(float_dep_out, CTwgt, CTacc, 1, tensor_channel,
                         tensor_height, tensor_width, // Input Dims
                         out_tensor_channel, out_tensor_height,
                         out_tensor_width, // Output Dims
                         kh, kw, sh, {p0, p1, p2, p3}, block_size);

      // Save the result
      ctx.value = float_res;
    }

    // E. RESCALE THE RESULT
    // ---

    // Perform the rescaling
    if ((processor != "dequant") && (processor != "convtranspose")) {
      if (debug)
        printf("\nRescaling: \n\t rescaling factor=%.18lf and offset=%d \n",
               scale, offsetC);

      ctx.res = rescaling(ctx.outC, // vector (int32)
                          scale,    // rescale_factor (float)
                          offsetC   // offset
      );

      /* A direct convolution's OUT is flat; hand it on in the canonical
         block-tiled form so no consumer needs to know. Rescaling is
         elementwise, so converting after it is equivalent to before. */
      if (reshape_info == "direct") {
        const int out_ch_pad =
            ((out_tensor_channel + block_size - 1) / block_size) * block_size;
        ctx.res =
            relayout_activation(ctx.res, out_tensor_height * out_tensor_width,
                                out_ch_pad, block_size, /*to_flat=*/false);
      }

      /* Write the rescaled int8 back into OUT, as the board's in-place
         rescale does, for a consumer whose INP is aliased to it. */
      if (ctx.mem_outC != nullptr && !ctx.res.empty())
        VTAMemCopyFromHost(ctx.mem_outC, ctx.res.data(),
                           ctx.res.size() * sizeof(std::int8_t));
    }

    // Dump logical NCHW values, retaining the arithmetic dtype. Floating CPU
    // intermediates live in ctx.value in the same blocked layout as ctx.res;
    // output_tensor<float> removes block padding without quantizing values.
    if (dump_layers &&
        (processor == "dequant" || processor == "convtranspose")) {
      output_tensor(
          ctx.value, block_size, 1, out_tensor_channel, out_tensor_height,
          out_tensor_width,
          construct_sim_output_path("fsim_out_" + ctx.suffix + ".bin"));
    } else if (dump_layers && !ctx.res.empty()) {
      output_tensor(
          ctx.res, block_size, 1, out_tensor_channel, out_tensor_height,
          out_tensor_width,
          construct_sim_output_path("fsim_out_" + ctx.suffix + ".bin"));
    }
  }

  // 6. FREE ALL LAYERS
  // ------------------
  if (prof.status && debug) {
    std::string profile_json = (*prof.status)();
    std::cout << "\n--- Profiler Status ---" << std::endl
              << profile_json << std::endl;
  }

  for (const std::string &layer_name : loaded_layer_names)
    free_layer(layers_map[layer_name]);

  // Free the VTA
  VTADeviceFree(vta_device);

  // 7. WRITE RESULT IN BINARY
  // -------------------------
  // Get information about the output
  // Name
  std::string output_name = get_csv_value(dependency_map, "output", 1);
  // Output tensor shape
  int tensor_channel = strToInt(get_csv_value(dependency_map, "output", 2));
  int tensor_height = strToInt(get_csv_value(dependency_map, "output", 3));
  int tensor_width = strToInt(get_csv_value(dependency_map, "output", 4));

  // Get the layer
  LayerContext &ctx = layers_map[output_name];

  // Print if requested
  if (doPrint) {
    printf("\n\nRESULT LAYER %d:\n", ctx.id);
    printf("Final result = {");
    print_vector(ctx.res.data(), ctx.res.size());
    printf("\n} \n");
  }

  // Write result
  output_tensor(ctx.res,            // output vector
                block_size,         // block_size
                1,                  // batch_size
                tensor_channel,     // tensor_channel
                tensor_height,      // tensor_height
                tensor_width,       // tensor_width
                fileFinalOutputPath // filepath
  );

  // Return OK
  return EXIT_SUCCESS;
}
