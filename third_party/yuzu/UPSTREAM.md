# yuzu (shader recompiler)

| | |
|---|---|
| Source | https://github.com/yuzu-emu-mirror/yuzu-mainline |
| Commit | `7ffac53c9e67fa18d067114a8eb3e77c74bba68f` (2024-03-03) |
| Licence | GPL-2.0-or-later (`LICENSES/GPL-2.0-or-later.txt`); `logic_operation_three_input_lut3.py` WTFPL (`LICENSES/WTFPL.txt`); `video_core/textures/astc.cpp` Apache-2.0 (`LICENSES/Apache-2.0.txt`; FasTC's, © 2016 The University of North Carolina at Chapel Hill, as yuzu took it); all copied from the same commit |

Biwa is GPL-3.0-or-later; yuzu's code is used under GPL-2.0-or-later, which allows that, and the
ASTC decoder under Apache-2.0, which GPL-3.0 allows too. Every file keeps its copyright and SPDX
lines.

## Files taken

Each file here is at the same path under `src/` upstream. Taken: `src/shader_recompiler/` without
the GLSL and GLASM back ends (`backend/glsl/`, `backend/glasm/`), its `CMakeLists.txt` and
`precompiled_headers.h`; the `src/common/` headers it includes; the ASTC decoder,
`src/video_core/textures/astc.cpp` and `astc.h`; and the one for the GPU,
`src/video_core/host_shaders/astc_decoder.comp`. The SHA-256 is of the file as taken, before any
change listed below.

| File | SHA-256 |
|---|---|
| `src/common/alignment.h` | `4440c62ddecc661c579fd3adfcadaa746a7bf03f3a8739dae7785c7fed5888fa` |
| `src/common/assert.h` | `d3bb5b896a9c5c3b09ccf026c3c2bbfb1d54df5fa3871c89b030c1dcd43f7d7a` |
| `src/common/bit_cast.h` | `9041f2af44ccd5a1624b1e6d25e774d043f5244541531f3695d83eaa09758063` |
| `src/common/bit_field.h` | `9ebedce428eb8b5373fca22c80066abf549c3432b57a960b7dd37c14365f3d67` |
| `src/common/common_funcs.h` | `290cc5bcf2e982c42bda6053ff103c346d31490f8531a8d2abeaa41cf0117fde` |
| `src/common/common_types.h` | `aa87663022e9f28a2c6841aa84cd10e728ae1999aef614e70d6d19a3e3983455` |
| `src/common/div_ceil.h` | `f85599dec2eead00d74bed7603e1772ffa5ff15f3e5e5fc0a438156dc4fb1e29` |
| `src/common/logging/formatter.h` | `df350278148556486f99ffa3a36bd87588b83156d4a75e58eb58f9e4c045aefc` |
| `src/common/polyfill_ranges.h` | `158433e8de4e613af24b77b5e889cb9aee54f80c264aaa2465d89a95825e4f37` |
| `src/common/swap.h` | `19348826c1933304be38db309a391a2da613f93a869153400ad8effa2e197e62` |
| `src/shader_recompiler/backend/bindings.h` | `1bbe020437f18bed45a6d3aff4976e054088a8916a69052745ade3a8711f1ca5` |
| `src/shader_recompiler/backend/spirv/emit_spirv.cpp` | `9b922ccc2abf00dfa859682219189c7115506151da636075a028c6890eb7a95e` |
| `src/shader_recompiler/backend/spirv/emit_spirv.h` | `78cfed691b250030ab4f6fb11c4f0e7fa6daab828245ead6badc9e01404aee53` |
| `src/shader_recompiler/backend/spirv/emit_spirv_atomic.cpp` | `2e556696388a234fa28d945c5ec4f0a6b6ae5616ceee94d8fe7a786f50175db4` |
| `src/shader_recompiler/backend/spirv/emit_spirv_barriers.cpp` | `8f2e2985594f73903376cf712271710941c80846e48911b1147fc01359bf0253` |
| `src/shader_recompiler/backend/spirv/emit_spirv_bitwise_conversion.cpp` | `876baf0ae1003571e215da273fdce357f611ec799e398f85a90cb92dcb20a00d` |
| `src/shader_recompiler/backend/spirv/emit_spirv_composite.cpp` | `bcb6902ce4001afa1955ce9db1f31a2ce6b15109179723e459c096f22981e0ca` |
| `src/shader_recompiler/backend/spirv/emit_spirv_context_get_set.cpp` | `39efe51f98158d48dbf0f2f76d99da3ab4801b1cf107631ca32097698eaacccb` |
| `src/shader_recompiler/backend/spirv/emit_spirv_control_flow.cpp` | `dc2be739e9a7a30263e1680d272b1aa5984eed095b0636a50b52030bac0a9b08` |
| `src/shader_recompiler/backend/spirv/emit_spirv_convert.cpp` | `438f26355cb75144c35b757b377a3fd3afc2e3310b3617e705dcc065c2f86fee` |
| `src/shader_recompiler/backend/spirv/emit_spirv_floating_point.cpp` | `508cc41281f95c42f26fceed926b8af4d6f5af026c63fc21e81477968e68edd0` |
| `src/shader_recompiler/backend/spirv/emit_spirv_image.cpp` | `f38b39dbf73a69ed046a65fcfa306a3bae7a60c5c001de69e8b3df78de58075e` |
| `src/shader_recompiler/backend/spirv/emit_spirv_image_atomic.cpp` | `687ef9518f3c652ddb1c229b7ce70fdc27adc15afe4c6eb5619a4efd72c54bd8` |
| `src/shader_recompiler/backend/spirv/emit_spirv_instructions.h` | `af254938ebc1b97e0b643ba3da9491ed163517ce25c72d7dd261d2ea4b9f78e5` |
| `src/shader_recompiler/backend/spirv/emit_spirv_integer.cpp` | `7c9f197f393506d933c86ee96f414e407e3df1f4be083023517b3a6114e6869e` |
| `src/shader_recompiler/backend/spirv/emit_spirv_logical.cpp` | `a93745b8473a87b987a2342e7e7a2c22e934e2ddb555d63ec70c6ebb02fef60a` |
| `src/shader_recompiler/backend/spirv/emit_spirv_memory.cpp` | `cd85f2ba4b3288b9edbfbd4106328401ea38ebc4323341b6427df9dab37278e3` |
| `src/shader_recompiler/backend/spirv/emit_spirv_select.cpp` | `46e5007581040d13a656b9358fa5874a985d60f6b72d5b484c001fd95ca4811d` |
| `src/shader_recompiler/backend/spirv/emit_spirv_shared_memory.cpp` | `4cc66fd1bb4f792fdc1d85de32b4e6fb323f9c7f729ec1715aee14a2ba1ebe86` |
| `src/shader_recompiler/backend/spirv/emit_spirv_special.cpp` | `49a886a85dddd1ec455086ac6d59e0e056b61c839f1c9c6c4d35d6f19b3cf95a` |
| `src/shader_recompiler/backend/spirv/emit_spirv_undefined.cpp` | `43f8f1f672708080a6dd4a1f512d58e9e9ddd70552833a4ae96437c8d8cfd004` |
| `src/shader_recompiler/backend/spirv/emit_spirv_warp.cpp` | `df27e324866d907e902f588c437df8d108dba471fdc77aa8e2140838f07b079c` |
| `src/shader_recompiler/backend/spirv/spirv_emit_context.cpp` | `e3d486412b1947beb3616e289133d17032fed6230d52edaee558927e4f83ca80` |
| `src/shader_recompiler/backend/spirv/spirv_emit_context.h` | `ac76189b447567e802346e85b924ce114e6a24e47ec6ef2bbeb2d3c1d5ba73d6` |
| `src/shader_recompiler/environment.h` | `e759103aff1a5355d09865e6bf2f6c54adb28cc90fa4b3694452c85f34d62f9a` |
| `src/shader_recompiler/exception.h` | `ac6ac60fc7208a49e8e33bc9081cff686ed8409bff163c62c4d625c15a491801` |
| `src/shader_recompiler/frontend/ir/abstract_syntax_list.h` | `8a3d6e084efbe67aefa4729c244f1ba30f199607c7af012b925188e359ffc6e8` |
| `src/shader_recompiler/frontend/ir/attribute.cpp` | `5c2597899f7f7a7e979d57d8893e03006f1059f8ce863d2c7a91c2ab6d7ac2fe` |
| `src/shader_recompiler/frontend/ir/attribute.h` | `70855c95ec1176c46a8427b79aa01370fea2972238190f6668c40fceb9f442d6` |
| `src/shader_recompiler/frontend/ir/basic_block.cpp` | `a23fd4bdea1889da3d99e8e6b6f00f42effefd1077b52e05072b1ec641ab85d9` |
| `src/shader_recompiler/frontend/ir/basic_block.h` | `4f884e45ab202a5cf8d130bbd082ab8e36bd8d2a6d528b01d1d6fd2c15d402cb` |
| `src/shader_recompiler/frontend/ir/breadth_first_search.h` | `b981f1675737e2611d4a33f66b1b561476585703b1594a5b987811e787f8c365` |
| `src/shader_recompiler/frontend/ir/condition.cpp` | `e626e3ea439c44c5b1674e7fd42672cd2d36fa4c8a58ba549637009be673c869` |
| `src/shader_recompiler/frontend/ir/condition.h` | `80c4922ecaf19795f27b13536042fe99c86c06bbc256d8736573900aae04676a` |
| `src/shader_recompiler/frontend/ir/flow_test.cpp` | `545a6f2b56c1e725de374eaa50f375d6f1ccd8ae3783c499e07a8dd34c0d319e` |
| `src/shader_recompiler/frontend/ir/flow_test.h` | `6c48630244f9d552b221245d5bfb8dfeafeffb87fedf575b61144c869de156fa` |
| `src/shader_recompiler/frontend/ir/ir_emitter.cpp` | `be2ec194d1535eb5393304798cc99b2ae2b0fdb392d8e4b2f92e34275515db65` |
| `src/shader_recompiler/frontend/ir/ir_emitter.h` | `065bf5c242cece3a6536b4316dcc459406cb3b9bca4d8e18f758d0217a247a25` |
| `src/shader_recompiler/frontend/ir/microinstruction.cpp` | `dec315a03275eb3880847cef8662a253a7dcf2ad0f9768af11dc4e61894620a7` |
| `src/shader_recompiler/frontend/ir/modifiers.h` | `800fa207c30eb64cd5ea1d3bd75aa89e8222c1dcea56a2ce01da0920f8021b29` |
| `src/shader_recompiler/frontend/ir/opcodes.cpp` | `91fb1790d58c1c66b4d86d013d2019b72307cd6199a1b7b3ae0c97a5b8b4f428` |
| `src/shader_recompiler/frontend/ir/opcodes.h` | `d152806c341dd331be66ed94a25dab5540148d2ce96acd6f82b4be861974e003` |
| `src/shader_recompiler/frontend/ir/opcodes.inc` | `296abb6d3624fb12b585e52e16b740d9d7f635b3541f446493ab106d05278a19` |
| `src/shader_recompiler/frontend/ir/patch.cpp` | `d6c46973a4dce9f7b6c80ea24a87aaf4b581421db527edf9b8b3d6a71854ba23` |
| `src/shader_recompiler/frontend/ir/patch.h` | `ad2c58a5b4a9c0bd16da7b88f55985ead9a08e02e35787ce4ef1d81b8c82cc9e` |
| `src/shader_recompiler/frontend/ir/post_order.cpp` | `59b366eaeee4132666d4214956c66f2770754f838fe59a35c6c85e435cd44793` |
| `src/shader_recompiler/frontend/ir/post_order.h` | `85d4bafcaf2aea06e75f9cd29497b166204db73d1c2679ad066846ed8cbad682` |
| `src/shader_recompiler/frontend/ir/pred.h` | `08c8d95ac9882c5465a587007a850154b71e826cfa2518818cf2ef7ea72affe1` |
| `src/shader_recompiler/frontend/ir/program.cpp` | `56ee38add1a77271f3c57d47fbdd2106caa2a3a8c66747b26b6a94461db62a5c` |
| `src/shader_recompiler/frontend/ir/program.h` | `c5d294094eca387b2bf3891e6254887ad3737fa790af85d02ea1f16106f88d31` |
| `src/shader_recompiler/frontend/ir/reg.h` | `70161aa52578252f24244496414e21cefe2ac18760956cf290c6d6bf951f01e8` |
| `src/shader_recompiler/frontend/ir/type.cpp` | `734328384ede91a553e165ca21ba30ffa0d4653edf44d0508e7299a2b960b793` |
| `src/shader_recompiler/frontend/ir/type.h` | `6883391837ab49bfe6c73a29295beceb2fe3accf4f270eb213932c8d37e7669f` |
| `src/shader_recompiler/frontend/ir/value.cpp` | `161e9900799210af1ed4e7c499dbb703eb6a98238eceaa99c58e18152f8b34d8` |
| `src/shader_recompiler/frontend/ir/value.h` | `96cfb9deebc9127884ebdd359ec6a54fa34d2a306909724cd47fb107313e3630` |
| `src/shader_recompiler/frontend/maxwell/control_flow.cpp` | `8f340c2c8aadbe609ac8118b4b1fbd7bcad63af12bcddd00265003506c8f6e61` |
| `src/shader_recompiler/frontend/maxwell/control_flow.h` | `6c5810a9a378f1c39ae2fdf8bbc4f40feecafa931d2faec5f1d131f83a9ab947` |
| `src/shader_recompiler/frontend/maxwell/decode.cpp` | `2bf345aadc6a288ebcb88241e267d533e96f98af79036c2935190920fdc96737` |
| `src/shader_recompiler/frontend/maxwell/decode.h` | `104eb1009ec933f883fe0700a30ccf7c58a7a2a1d2a04aec504e4fb7635f0490` |
| `src/shader_recompiler/frontend/maxwell/indirect_branch_table_track.cpp` | `850ba654bdd172b7b1a67d6cf8040eab310b4750b641211da527ef5f88cc5b2d` |
| `src/shader_recompiler/frontend/maxwell/indirect_branch_table_track.h` | `9d48359b94a963a3726e1df40b1f95ccd726bb6c33e3871f8629be5d6d724361` |
| `src/shader_recompiler/frontend/maxwell/instruction.h` | `290fc9932c611e614ec66090f143afb7a1b4fa9730d06af53c231395bd1d2ebc` |
| `src/shader_recompiler/frontend/maxwell/location.h` | `f0461c1fb9bde785a6ec1fd2c71333993f2ef5c9d2fc4b1d281d47e319d62068` |
| `src/shader_recompiler/frontend/maxwell/maxwell.inc` | `9123dc2d2a8597a3593f0e7709906d0d2334f15515981188856e4a6e28fdc500` |
| `src/shader_recompiler/frontend/maxwell/opcodes.cpp` | `e4cba06e6e9b865515213a2cd1740a0398cf07945808aaa97e0c6753f18dbc81` |
| `src/shader_recompiler/frontend/maxwell/opcodes.h` | `1d56d52f293d2d94e2eb1e65afeacf9eb68c50a8374ae2764d06d5ba4d65ebda` |
| `src/shader_recompiler/frontend/maxwell/structured_control_flow.cpp` | `9ce9a4f21a967ff5aed05ad3559d713ff760056021a23ec7c720821c79322270` |
| `src/shader_recompiler/frontend/maxwell/structured_control_flow.h` | `9bae1f4588042dae5efacf1f5b6df153e523af598a17077121c96dcfe245e168` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/atomic_operations_global_memory.cpp` | `5dc2a9cc8d9c5ce4fb21f4fd8ea4ffc9d6b73bd8a05ea8e07f11eb550b050bb3` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/atomic_operations_shared_memory.cpp` | `d0f737b12f366d41c99b8071b5d4aeec357fc955b486208a3cb207837d884f4d` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/attribute_memory_to_physical.cpp` | `a1ebdaf30d1932daf878242a8eda9c3bd93afb322adb7a098fe0074c5a382541` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/barrier_operations.cpp` | `a4dc0648526bea8ddee1da716119b4afc9afa8aab1ab3cae315a4918cb0f05e3` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/bitfield_extract.cpp` | `03802f0b90166c7f4f6332c3fa4730121365fa773ca66a7dca9c3b91e10a358e` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/bitfield_insert.cpp` | `8c7812fa7e0882634aacb0a9eca42033a8d0e52d7a3d304eb3b12210a427a415` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/branch_indirect.cpp` | `5281c675ca5eadf5741e81e148cdb290c453a25f6681271b8f16e769cd879903` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/common_encoding.h` | `fbda15a143aca63efc1fa4aa4ca396a08345f93b66b973c840be0897851a0302` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/common_funcs.cpp` | `9cbd20254c02cb45f8faeba6fbd75cc3fc964d928916df2eaa212e5dc0aeddc5` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/common_funcs.h` | `65cdf08f3d30421484f62c4b7136efd386abcd70c6febb33cc02241dfe36898e` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/condition_code_set.cpp` | `e89dd4305bd79906cb5c61ababbbc8b4a14ed3ef3cb541ac855e5756a9c45657` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/double_add.cpp` | `3b3b154722ce1299ffcee27f9598bc2fa12d97c2a9008b36ae4987d01566516e` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/double_compare_and_set.cpp` | `0589824a019da3663402b029caf3e1c448307bc13d3ce95751e4788cd526dd28` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/double_fused_multiply_add.cpp` | `75fdd32d70bd1ad1509ce5739e50b5bb971ab67e825402305befdc3c2d7fa662` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/double_min_max.cpp` | `0fb94a00167ecddfb52c0cce5c8cbb4fbc9d6e80261cb235c42e67c4e6817e23` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/double_multiply.cpp` | `7f0efd2d762085ff4e375bbc590c0e960fcb8dd01a47fe80f4e844f397dd912a` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/double_set_predicate.cpp` | `d34bb6c89b58f5f7344e74b8328582461a534e640cb7d1a57b04007a93fa1e2e` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/exit_program.cpp` | `ec9ee1dcd568c09f09eb97678ad85999d2ff186b7ef2251e7324fd36f047f814` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/find_leading_one.cpp` | `c16713fc42f1f952b417abc4b7b9671818b7937c3032a7225409fa7ad286520d` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_add.cpp` | `3510de66ee08cfd671aa009dc75f57eb62773b53843ceafd68eb53c0a51e0eb4` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_compare.cpp` | `459eb49d55dfc0ce8e082c8b41c01e7de4c520cb361c2982cba70fc3824e2d19` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_compare_and_set.cpp` | `a174a322ce0f12ee6d7e5af63484e2b86ea721a837d9b272aa5ecd49dec0729b` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_conversion_floating_point.cpp` | `f00ef6591c86da0670624952811665ff881c982d9cacae76b3667a3fe268a2f1` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_conversion_integer.cpp` | `8bc48e16fbd2fc4c0bf1dd5a16d3f0e3f0017d6d0ed47da5b815d4619139b3c5` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_fused_multiply_add.cpp` | `4affb74c81dfbaf73e8ae3926278ad31937701785f849a61cbc8918d8daea2cb` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_min_max.cpp` | `dcf2362aa389310133e8c9257e513ac286fb22872b294ca760b1fd177ad821d0` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_multi_function.cpp` | `bbcb868146883ea7ab42df57af57a08e43d32f52f97303dfb5c5b13152baa7e6` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_multiply.cpp` | `bf753d2fe608a3315d8281522f75abb09889d2326847b0d42865b2c5d2dda469` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_range_reduction.cpp` | `45167d18272f5ad57cdfd4d15b1e0b284b45d45a7751d9b7cdb3e01b2c009c88` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_set_predicate.cpp` | `e7d7b2271651a2f07b348c4242c40402ce1f5bc769716bab2f542af6fc9b5385` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_swizzled_add.cpp` | `e13a7dcb1b1644626d2236357671d4b8a10a41cc4d8a85f10cdcf577659acf12` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/half_floating_point_add.cpp` | `7dbb6199fe41e438fbb1d6c912c1189056c69ac518539029e17e9e1193993a32` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/half_floating_point_fused_multiply_add.cpp` | `e1b90fc4c0286567467a02dc6da7bbe4bb577322071c7fb41a75684d53c2a62a` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/half_floating_point_helper.cpp` | `fcaf823612aee13845370e0efda9b7a662cbc6b978b5aaf5825ead56365fe6eb` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/half_floating_point_helper.h` | `a6251b99d5520e11265759637241338d4a04865150318c251456549a1fa4e10d` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/half_floating_point_multiply.cpp` | `a97f8a353065025c628a81187dc9a154aad2374a2461e2214c3d36e0ef3ba738` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/half_floating_point_set.cpp` | `72913019fb0f9ddaafcd2d8876717a0ba4150ee16ed8388136f3ec63c496ca40` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/half_floating_point_set_predicate.cpp` | `440980fb83a8efc7cda40bf5ca72aaed88b406f26a28cd5d15deeba68ec922ff` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/impl.cpp` | `06949c98c9f7ed71b9720f29de0c7f236def9d61045a1b887b362d1657032ade` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/impl.h` | `5d82d61b12a5e594c837814cca1fac64da68c67750663dd5003c6433852107fa` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/integer_add.cpp` | `60e3b7bb1aa0ab3fef2b96580fc2c0bf1a2b688f6bcb982f9eaf9e018b3d0b08` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/integer_add_three_input.cpp` | `253bfecf8e53afb3b997cee52f8d6d542e8549d53d0bd9c8777ba9b20773b7b0` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/integer_compare.cpp` | `237fde68714725ace97d1ce2edd01f4051b9bfc09949c164ecf4e9c739526eb8` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/integer_compare_and_set.cpp` | `c4c93bc8f32d3d727f9821ab2dd4e696f150e570cd1fa65d846c1d8ba0d61115` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/integer_floating_point_conversion.cpp` | `e0ffb99f9d69ca521ecdf6124d10e58816a40ab0d3942529ff59fb654e5fa758` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/integer_funnel_shift.cpp` | `b7572415e7d4a48e8a0cca99ffc5eb5f8c1dbb17b5b204dcd3caf56bfce60396` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/integer_minimum_maximum.cpp` | `1a3d88110189ce07d43fc8ac1148a7b4d2a4e7d1b07b84d060290a140253155a` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/integer_popcount.cpp` | `09498c151d5623e0a41136cb4d5db96604b2a46ba223e287f5a7d9453f30e94f` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/integer_scaled_add.cpp` | `333cdf81ddfc2499426de449908c75c59e9345791d6f9535efc92b8c89ebd636` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/integer_set_predicate.cpp` | `865619d0ac0563df38cbe212fe5cedc904d9e86d37d320e6b161e59b471845e7` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/integer_shift_left.cpp` | `0ab3de44400a523dba9817e4fc67eea1f16a91e17562c956ef94c6bb4b453d30` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/integer_shift_right.cpp` | `ea2aff2a99311e0b41c30129c11eb65a6263624d51af3576e8f27c108b869dd7` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/integer_short_multiply_add.cpp` | `ef4e450fa08a7215e332735d35ae8c18341365c2c7582f8bef0454c3707505e3` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/integer_to_integer_conversion.cpp` | `f15a7c567db5db9029dba3666b81304ecdfb8b27ce0792606b819cda0695ff9f` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/internal_stage_buffer_entry_read.cpp` | `cb4cd21961bd091d4723db9444fafbe3e58f60e9bf9470597a941f798e2d3e96` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/load_constant.cpp` | `0b4724e17668cfab53e5847ac6d5af5f9baa65eb6ad465cb0a46d86b247fad86` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/load_constant.h` | `b0f86e7bdd5874c27eff8f2f2e895aaef036ddd03b11bbf002c965f97fa779a2` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/load_effective_address.cpp` | `e6547e90ad2092c96bb7ea154e7bffae37b5083fdf8dd72e14944989f28bfc60` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/load_store_attribute.cpp` | `a1ff56abac2f4bdf5e7b677fa6bb90477cd0c68db7da231c618f0c34a0ed6254` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/load_store_local_shared.cpp` | `ad384bf9105bcff8e72997d990a1d13329db5997213795b1196cd88e5f2bc9d0` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/load_store_memory.cpp` | `664c64e6399d620bf7ebb0083e4f6539fa88c3f455846fd742925ea7416c70cf` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/logic_operation.cpp` | `e830df5b5cd7d4421f2f086be13b583db789f4c4ce5a632d89a962e1e71e9142` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/logic_operation_three_input.cpp` | `fdb97ea691af860bb6d3118f343b7436c5825b46da383798d6a8222612a706a2` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/logic_operation_three_input_lut3.py` | `1e267e1f629dd4e2a03248c427917ef88fd1c0dc6d3307ab2236262bc936f5b1` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/move_predicate_to_register.cpp` | `934315224849ae9bb6fa0131e99433be2186d7573d6e18c3368a92b51743803e` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/move_register.cpp` | `3094f0116eae008417b49d971487054797a50c1f66a760d085513754022b5f3d` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/move_register_to_predicate.cpp` | `06d625121215c1628b58579576cd6d306ea1a003460e0d5abdc3a3a7cbc78ce9` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/move_special_register.cpp` | `a6c9497d09ac6e3781b0a1a209ba72e69d541588a5715304259ad9ed32a96a22` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/not_implemented.cpp` | `fbe7d9086e9a84d28077d75e5c8d5f8a230603d27fe34da291d6345bb1c1a15a` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/output_geometry.cpp` | `37f0accf45e57be2cc3fa50f25012660d8cbb5ebc9b1d66d0a926fc5e32e630c` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/pixel_load.cpp` | `f0b0139e4cdaaa3380daa4b1d963084c1495358b3afd6afb321aac32d5341baa` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/predicate_set_predicate.cpp` | `1a47cc93a59b2665d74f7d5668412b6022b392d8102ab5f813d81cabad902bbf` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/predicate_set_register.cpp` | `cd676900c9353c8d3a5a3e2908c358ca973e1dda2b2c9be6cc55f5fb77d065a5` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/select_source_with_predicate.cpp` | `4f5540a3fd22227f438a18bd1cf08443eafa5ced4c53ee6c1c05fd44f61d6513` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/surface_atomic_operations.cpp` | `6a966708d8b2102b923af6e0fc85154c1cda2238c38cbe540b0a4c9665041579` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/surface_load_store.cpp` | `991f9d8ba190e45a4da8fdb48cd83fc0c4e3f53bdbd8e037b344f27fbe169ee4` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/texture_fetch.cpp` | `d84f1e120c8608ad8f9c39fbfd4b5adf859a61532c3390023c743510bd40d2a1` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/texture_fetch_swizzled.cpp` | `5bfd85bab088cf3362e4cb93caaf1313f816092078a5cf982ae8228486e33eb7` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/texture_gather.cpp` | `e1048c4f4aa51e24c83819f7cb7430cac4233cb489b5dffc39b6728c1fdf3614` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/texture_gather_swizzled.cpp` | `b9a20d56a58982f21c25f826e5f8816092e4d265558caa8e333eca6129d93e66` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/texture_gradient.cpp` | `7c805b18a6c6bc4f58e6935d654849b33eb35bf6eb0d6d213490fb2750ea62af` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/texture_load.cpp` | `f3a4cf8ab02d9b80eea69a4e1c67bccc32a904f948a5310f004e29b245b15dbd` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/texture_load_swizzled.cpp` | `139c57e8c2c1cb8726d622aec79a1c9cc45aad59b0e74b2f6c3b1545e5019049` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/texture_mipmap_level.cpp` | `c55f8e652e529921a08effdcb629d7199ff7ace7c543b25b310e33b47a8abed1` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/texture_query.cpp` | `a20146ca2df5fdf7738f76c5f2dbe3f317a329f8c31274b1742fd3c8fe7d477b` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/video_helper.cpp` | `1050ba9fb47de137bbb810ee20e54a384b75006868ce6da854c8acf20a7be23d` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/video_helper.h` | `528c4c4ba82ae97976666e514b7dfdc0d042cff49fec27ea30bb4496600dbfb0` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/video_minimum_maximum.cpp` | `ef88933f2dd05b83f1ce4dc676bcaad7e293a0ae60324383b5f1b6c8624be829` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/video_multiply_add.cpp` | `57435c68d12c086a1de8c2b100d0de909b6c0f4b1ef00ba7338330d2d6fccf1f` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/video_set_predicate.cpp` | `fa934e3140b6ae0db5412e5bae789eaccba949ec9806a5e133bb09c2c5b3012b` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/vote.cpp` | `a950f894d5a86b44dd4f343c371baf26f43443d91d957c9dfb3659ba74f596e2` |
| `src/shader_recompiler/frontend/maxwell/translate/impl/warp_shuffle.cpp` | `1e8e61eacc695d9fbfbe72d7353150d2d9dda8b1958a2636360583c24af16924` |
| `src/shader_recompiler/frontend/maxwell/translate/translate.cpp` | `5175a19ba9763d894bcb38935896f1d4bc5cc395534a8f4e0bb175e7f8493e0f` |
| `src/shader_recompiler/frontend/maxwell/translate/translate.h` | `d1a35607624620eb5e1406d8feb780e4d0d78fb7253bf993840f4f0b0cab5ce3` |
| `src/shader_recompiler/frontend/maxwell/translate_program.cpp` | `07a6445b15abc64a4bb561b14824cda88d3e6ca2eba76fcf3f998b974eaaabbc` |
| `src/shader_recompiler/frontend/maxwell/translate_program.h` | `bb3f9e4b76e007b08b985395cda01c790f5761359569d71315f34175b6f3304e` |
| `src/shader_recompiler/host_translate_info.h` | `a30f4b799ed32aa952409de7d2d1b056cb71b1846ef0c11e25cd73ab99a738aa` |
| `src/shader_recompiler/ir_opt/collect_shader_info_pass.cpp` | `d20c6f5f1277f31d3c88253afff2265673cdbb108d48ed95cfea1a3c19b4371a` |
| `src/shader_recompiler/ir_opt/conditional_barrier_pass.cpp` | `73560f91e56e7129c4b090a577b6536c64a299dce2903ecfed895366fcd59dd1` |
| `src/shader_recompiler/ir_opt/constant_propagation_pass.cpp` | `66d6367c8982f3e8f0f282b2198f7fb970e520d39b690afdd95233263b4b94c2` |
| `src/shader_recompiler/ir_opt/dead_code_elimination_pass.cpp` | `7f4f5031f8ac7db517edb44fe813cd47344a9749d2a705fa9ff43b86d6bcbad5` |
| `src/shader_recompiler/ir_opt/dual_vertex_pass.cpp` | `3e5ecf374285c8ca3785a188af731038a375eb782059d689007efa41351f3131` |
| `src/shader_recompiler/ir_opt/global_memory_to_storage_buffer_pass.cpp` | `b2ce17233a45977700e1c4ade5655fd2cdaaf1cc44176c01e3f7242f4d9534f7` |
| `src/shader_recompiler/ir_opt/identity_removal_pass.cpp` | `76c60d630666ccc1ccbfc60fb20fcbec83e26059782ae5974bb9575c00c7f468` |
| `src/shader_recompiler/ir_opt/layer_pass.cpp` | `b54783f49495f854bd9a8b4dc1a7b0f391d7c5855ae3005e2ae3e7159d3ba0e4` |
| `src/shader_recompiler/ir_opt/lower_fp16_to_fp32.cpp` | `4e0a38224992cd5305cba4c1a33b71a086bfd88b224a947197c84616f7730694` |
| `src/shader_recompiler/ir_opt/lower_fp64_to_fp32.cpp` | `fc947541ac92e5cba9969574eef50cc9a5ed51e956a9ed350a355890f4a57b1d` |
| `src/shader_recompiler/ir_opt/lower_int64_to_int32.cpp` | `b27fa0c8fe0f80d74bbf71dd1fb2995be159b000b0b586b69ac7e5701155ea74` |
| `src/shader_recompiler/ir_opt/passes.h` | `5d25fbfb287f5b4c7d3963ee95cbee7b7fbed91ac52d6e41bf89f0316cfb42f1` |
| `src/shader_recompiler/ir_opt/position_pass.cpp` | `be96683994f1837c8679a35140712047cbcb4100767e066a4a62a7319994164f` |
| `src/shader_recompiler/ir_opt/rescaling_pass.cpp` | `1d95c6d27a747baba4b41010cbe35afda474b994e2ce721deaedab709e7f358b` |
| `src/shader_recompiler/ir_opt/ssa_rewrite_pass.cpp` | `76b9d8e6f0e732707462c37b1159614040e470624b6dd5b63fc090b8d01df391` |
| `src/shader_recompiler/ir_opt/texture_pass.cpp` | `bda872e626b08a76a4b6484c1e9ecee5444c8fc9971a2db0593bb23763dfb33e` |
| `src/shader_recompiler/ir_opt/vendor_workaround_pass.cpp` | `d61ef5701770758483dbb17c962461cd2032b2f5325bdd0256aaf5856516ed64` |
| `src/shader_recompiler/ir_opt/verification_pass.cpp` | `81ef1acc2aaa1367c43165bcf7319a00dd0e12dcf7410b40c25a59f8589e9220` |
| `src/shader_recompiler/object_pool.h` | `bdc825b50ea19aa09040c924b7a1b47cf2bd6e8ff2ed96150a822259d21af2dd` |
| `src/shader_recompiler/profile.h` | `f1990e5a9e3d0af08c17d540403dc9a8c001d121b15bea8e5054435dbb3c6765` |
| `src/shader_recompiler/program_header.h` | `01d7fc51fc18df5e7631b96a73f0c5ba50bf8063d9a1fd4fbd106261258654b3` |
| `src/shader_recompiler/runtime_info.h` | `fef648c226d4e057dd9cb83a1b990076a48bb53b786ef003881e03619ee3a647` |
| `src/shader_recompiler/shader_info.h` | `912f5228b9ad7c0fd2dcac0edd68b4263d94c12f330f17a82740f1c28ac51972` |
| `src/shader_recompiler/stage.h` | `6f50eafd32df622328adb633de31ed5469c8e8c3f2118429832088cebda1619f` |
| `src/shader_recompiler/varying_state.h` | `087abc450bf11ad4efcbfb27419b178003628d7fb2b6af9570535e97f7ab2d5b` |
| `src/video_core/host_shaders/astc_decoder.comp` | `fef0ce5ea40ce89d41a52d9868739b59fd2758460d597db6a8839096a458b376` |
| `src/video_core/textures/astc.cpp` | `f75ad0d034c0ad4ad10c2651f2ebf8b09d0f84ff9a8f6d911507c107371094b7` |
| `src/video_core/textures/astc.h` | `5a7ae2b28afd4f162ac092f7751c25b1826a0d0352a077e37f85729633ab0675` |

## Changes

- `format()` of the fmt formatters is `const`, as fmt 12 calls them (yuzu built with fmt 10, which
  Clang 23 cannot build): `common/logging/formatter.h` and, in `shader_recompiler/frontend/`,
  `ir/attribute.h`, `ir/condition.h`, `ir/flow_test.h`, `ir/opcodes.h`, `ir/pred.h`, `ir/reg.h`,
  `ir/type.h`, `maxwell/location.h`, `maxwell/opcodes.h`.
- `shader_recompiler/object_pool.h`: a chunk's `Release()` destroys the objects it made. Upstream it
  destroys only their `Storage` unions, whose destructor is empty, so every block and instruction a
  translation made leaked what it allocated (LeakSanitizer finds it). Their destructors only free
  their own containers.
- `shader_recompiler/backend/spirv/emit_spirv.cpp`: a stage reading the lane masks
  (`SubgroupEqMask` and the others) declares `GroupNonUniformBallot`, as their built-ins need it.
  Upstream only votes, invocation IDs and shuffles declare it, so a stage reading only the masks
  (S2R SR_EQMASK) was invalid SPIR-V.
- `shader_recompiler/backend/spirv/spirv_emit_context.cpp`: a fragment stage's lane masks are `Flat`,
  as Vulkan asks of its integer inputs (upstream decorates the invocation ID only).
- The same file: a stage that loads or stores only bytes or shorts in storage buffers declares the
  buffers as words where the profile has no such types, as the loads and stores then use them.
  Upstream declares the sizes used only, so those shaders were invalid SPIR-V.
- Sampled textures in an unsigned integer format: `shader_info.h`'s `TextureDescriptor` and
  `backend/spirv/spirv_emit_context.h`'s `TextureDefinition` gain `is_integer`, which
  `ir_opt/texture_pass.cpp` sets from `Environment::IsTexturePixelFormatInteger` (upstream asks it for
  images only) for a texture not sampled with a depth comparison; `spirv_emit_context.cpp` declares such a texture's image of unsigned integers, and
  `emit_spirv_image.cpp` samples, gathers and fetches it as unsigned integers and bitcasts the result
  to the floats the IR expects (a depth comparison with one throws). Upstream samples every texture
  as floats, which Vulkan leaves undefined for an integer view such as a stencil.
- `video_core/textures/astc.h` includes the headers it uses (`<cstdint>`, `<span>`), and
  `video_core/textures/astc.cpp`'s `Decompress` decodes its rows of blocks in the calling thread,
  one after another, instead of queueing them to yuzu's worker threads (`workers.h`, not taken).
- `video_core/host_shaders/astc_decoder.comp`, for Vulkan only, reads blocks in rows, already out of
  their block-linear layout (upstream untiles them itself), and writes RGBA8 texels to a buffer
  (upstream to an image), those past the texture's edges left out. Its texels are the CPU decoder's
  (`textures/astc.cpp`), bit for bit: weights are spread over the block with integers (upstream's
  floats round some down), those of plain bits get the step from 0..63 to 0..64 as the others do
  (upstream leaves it out), and colors are rounded to 8 bits as there. A block the format reserves
  is all zeros: one with more than 64 weights, or weights of under 24 or over 96 bits, with more
  than 18 color values or too few bits for them, or with endpoints of a high dynamic range, any of
  which upstream decodes, past its arrays' ends for some.
- Biwa's own files, in `biwa/` (GPL-3.0-or-later), stand in for the yuzu files not taken:
  `common/logging/log.h` (the `LOG_*` macros, written to a sink Biwa sets; the log class is
  dropped), `common/settings.h` (the four values the recompiler reads, at yuzu's defaults: no
  resolution scaling, no debug output, loop safety checks on), and `log.cpp` (the sink; a failed
  `ASSERT` or `UNREACHABLE` throws `Shader::LogicError`, so one shader fails to translate and the
  game stops saying why, instead of aborting).
- `CMakeLists.txt` here is Biwa's: it builds the files taken (the sources of yuzu's own list, less
  the GLSL and GLASM back ends) as `biwa_yuzu_shader`, with yuzu's `-fbracket-depth=1024` and
  warnings off, against fmt, Boost Container and Intrusive, and sirit (`cmake/Dependencies.cmake`).
  It builds the ASTC decoder as `biwa_yuzu_astc`, warnings off, against Boost Container. The shader
  is compiled by `cmake/BiwaShaders.cmake` into `src/gpu/src/shaders.inc`.
