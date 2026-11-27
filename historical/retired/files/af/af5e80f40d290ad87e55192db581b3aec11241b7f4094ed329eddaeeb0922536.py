"""Build the combined replay-cost changes against the corrected e3e table proof."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from hashlib import file_digest, sha256
import json
import os
from pathlib import Path, PurePosixPath
import re
import struct
import subprocess
import sys
from zipfile import ZIP_DEFLATED, ZipFile


OUT = Path(__file__).resolve().parent
LANE_ROOT = OUT
sys.path.insert(0, str(OUT.parent / "resource-core-thread-storage"))
from checkpoint_capsule import check_runnable
REPO = OUT.parents[1]
HYBRID = OUT.parent / "compatibility-9e33-current-allocator"
FEEDBACK = OUT.parent / "resource-core-hybrid-01-feedback"
SECOND = OUT.parent / "resource-core-hybrid-02"
THIRD = OUT.parent / "resource-core-hybrid-03"
FOURTH = OUT.parent / "resource-core-hybrid-04"
PLACEMENT = OUT.parent / "resource-core-hybrid-06"
CONVERTED = OUT.parent / "resource-core-hybrid-05-on-06"
CONTENT = OUT.parent / "resource-core-hybrid-07"
SAMPLER = OUT.parent / "resource-core-hybrid-08"
GPU_OUTPUT = OUT.parent / "resource-core-hybrid-09"
BUFFER_PARENT = OUT.parent / "resource-core-hybrid-10-on-09"
REGULAR_WIDEN = OUT.parent / "resource-core-hybrid-10b"
REGULAR_MIRROR = OUT.parent / "resource-core-hybrid-10c"
PRESENT = OUT.parent / "resource-core-hybrid-present"
ATTACHMENT_BASE = OUT.parent / "resource-core-hybrid-11b"
ORDERED_ATTACHMENTS = OUT.parent / "resource-core-hybrid-11c"
NATIVE_ATTACHMENTS = OUT.parent / "resource-core-hybrid-11d"
DEVICE = OUT.parent / "resource-core-hybrid-device-buffer-on-11d"
PREVIOUS = OUT.parent / "resource-core-hybrid-budget-on-device"
CENSUS = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/playable-original-access-census")
SOURCE = Path(os.environ["TEMP"]) / "nx2-gameplay-audit/sampled-corpus/archived-input"
SCENE_PARENT = OUT.parent / "resource-core-hybrid-scene-parts"
SCENE_PARENT_SHA = '5eb80e97f08581b84a4e54501f5760c74963413143550adab1f9a5f1547ae54b'
SCENE_PARENT_INPUT = '68b1374497e2e774ea1db519f3bab4658a7e7ba43af2ccc4846a18df64fdf7bc'
SCENE_PARENT_ARCHIVE = '775dc1db1009247f993da7bae19ca0fe743a7c426f76d49199a6958e89c454a2'
LATEST_PARENT = OUT.parent / "resource-core-hybrid-12g"
LATEST_SHA = '72c6b93db1d23c2defcdcf4dd2ff78f1529aa24ba33fb8521a50fa58a0260795'
LATEST_INPUT = '349a8c1f90b5586cbe390f10a595f3fd1a67b2f2f4560fee7b4fbec15248f99b'
LATEST_ARCHIVE = '855fdeaa6a330ac4564c2c5dd7b0ce104f505d85dad09731854243a4c5020ba4'
INLINE_PARENT = OUT.parent / "resource-core-hybrid-inline-on-12g"
INLINE_SHA = 'ef94128e180f40d989fec9babddf94ec9d88fe3a31ab100839a4fa762438718f'
INLINE_INPUT = 'fa4babbd0f60b2a9ae8aad49a4a462f5624e8c49865fd9d5da8ab640b132bd3c'
INLINE_ARCHIVE = '5c90fe236ede8d9e029e0b9d49a1c6f3a03bd47730c61e86d31857e2123dfcf4'
FRONTIER_PARENT = OUT.parent / "resource-core-hybrid-canonical-frontier-on-inline"
FRONTIER_SHA = '8ef0d12d0bdfb90e189056aaa3c9ac21d662f7ddf6a0df53d6fef7684568ead5'
FRONTIER_INPUT = 'd6d9bed4c0cf5cfbef6ca2b881083f29ddb61651fb37dea5aa82f884d5940206'
FRONTIER_ARCHIVE = '669b5f88a33a5aaec38b876838d85b5eaa728fbb78e8de928ad83011cff3ef42'
MIRROR_PARENT = OUT.parent / 'resource-core-hybrid-finite-mirror-ordered'
MIRROR_SHA = '56a6df9d698f723a84829f8c4737978e36fd55be247936ff085c55a49ae6cf98'
MIRROR_INPUT = 'ea75315398862458a504ff1d9b967c32db44ec6856cbd304a74123b31cab54d1'
MIRROR_ARCHIVE = 'c8c3d73433a01f5877930a434a6ce7382d95df6f58cd8f194ae87b5ada31066c'
GPA_PARENT = OUT.parent / 'resource-core-hybrid-finite-gpa-on-mirror'
GPA_SHA = '68f69401bc053ed05a8f4792f415accae5c5281c18ee1ab573e092eee26ef462'
GPA_INPUT = '27215f059a2f03e797da388464233fe183db760500c2172421bf11904fdfb955'
GPA_ARCHIVE = '9cbe2665b46b864a11b90294f5dea6193a0529366233cf238af792f6b51ec65c'
FOOTPRINT_PARENT = OUT.parent / 'resource-core-hybrid-finite-gpa-footprint'
FOOTPRINT_SHA = '011d4401f241e43216b9b2d6e027be34d690bd168048d1fa87c3b2dd4ddba0f9'
FOOTPRINT_INPUT = 'cdb6ed2a261aef08084fe1f8388b0ffbe4c341dbdb522c64899719f44072f0de'
FOOTPRINT_ARCHIVE = 'c3b67663bf974cc9aaf70325a2b2c9ce20aca7cb14755124dd56f74e0bbac2cb'
BOUND_PARENT = OUT.parent / 'resource-core-hybrid-bound-buffer-on-footprint'
BOUND_SHA = '50ad4c9a2520771a4ac95ad5be6d26abd922e0191ca4b06e4b39f91edc4c1a20'
BOUND_INPUT = '75d659eacc8b04edba1c916e6a515044534ec528d3508d42a30ed55bf6f01dba'
BOUND_ARCHIVE = 'a2747b7dc14c526a65e922ce3c2a570709d56acab8ae71487050c925bc0a9921'
ARRAY_PARENT = OUT.parent / 'resource-core-hybrid-converted-arrays'
ARRAY_SHA = 'ba192f3f666e9956a26ddc7442007c95f2cace0f4ed560f4a175eaa428fe8c52'
ARRAY_INPUT = 'de03e3636f9cfbcbbb727a7bf74587d8993d762350e05de764c3ff39efb7d129'
ARRAY_ARCHIVE = '239d20daeeabe8b1ccc0bd94023695320df91035a915a1435108fb210a7a2f20'
TRANSFER_PARENT = OUT.parent / 'resource-core-hybrid-buffer-image-on-array'
TRANSFER_SHA = '4cfab5cd108d84c4a520b3711b48f0ed72d659df12d244d2b07c6a429b8e956d'
TRANSFER_INPUT = '276034046344500bf885cfebad5bac929e6d6281a64589ab5a6f93c7f7629de9'
TRANSFER_ARCHIVE = '07498c6110640e7d4926fba341244647eaf77fcaf5571c7de41c2a58023a8f67'
READBACK_PARENT = OUT.parent / 'resource-core-hybrid-native-image-readback'
READBACK_SHA = '1f2e4de674cbb808d66d2e9462980ffeae866bf8775c104c058ef45177a368c4'
READBACK_INPUT = 'f05e9c3eebdfff3d660467c9663f454e9b9882430f716174d9aaa121bb5f0a52'
READBACK_ARCHIVE = '020e0e4382dc3eda5e973558e4231dc37a2ce57ad02b1dbc393b79c1cb222e37'
MESH_PARENT = OUT.parent / 'resource-core-hybrid-mesh-indirect-on-readback'
MESH_SHA = '24713ae8a49042396cf4741ad8707a72a399240eb3867c05c528c7d0ffb474b1'
MESH_INPUT = '5f03ce62bdba3dce3716e6a58c681927e49b6d20d67693353c1699b2aeddaed8'
MESH_ARCHIVE = 'd34a4e8dc4bb5b05b50861945656068e5fa5fe1b14e4f8956af16a99328ae5aa'
SEGMENTS_PARENT = OUT.parent / 'resource-core-hybrid-converted-segments-on-mesh'
SEGMENTS_SHA = 'fdd563ad3a40a3a9882e25296dc8017901889d59ac4f3cbfc764a73fedd2f955'
SEGMENTS_INPUT = '81daba2596ec004ab821fd731259c3ba695ffb90a22223bbaf59f15891434205'
SEGMENTS_ARCHIVE = 'e044b2d6c8bc059f0d4c37122f4224d2a13b5c7318432474c61c3b0e8d88cfc5'
RESIDENT_PARENT = OUT.parent / 'resource-core-hybrid-converted-resident-on-segments'
RESIDENT_SHA = '0645592ed40deb7d856f5a67c3a0fb09829c6d7157fb625447c5d092d330ec69'
RESIDENT_INPUT = '1fc469e234456a3a5b573214e792d0b1ed37929b387acd407891e26af9855773'
RESIDENT_ARCHIVE = 'af19d9ae56d6cfb980bbdf621febbff8455bb323016aa518654b89c79e8c3c8c'
RESIDUAL_PARENT = OUT.parent / 'resource-core-hybrid-admission-residual-on-resident'
RESIDUAL_SHA = '938557ff80bf042289ab96929b449a578169bb093d44b83be347e4771d208708'
RESIDUAL_INPUT = '26f6c4fdc709e9fced1a6216da0cc4e20588437562d40d1f84e0b957cd819780'
RESIDUAL_ARCHIVE = 'a5132839926f3734ac6192f8bc224a02de2670fb7e35a8b310125722ca73e35f'
WRITER_PARENT = OUT.parent / 'resource-core-hybrid-native-writer-set-on-residual'
WRITER_SHA = '0d29167f245c0521eac69a28c7f4d2df72b203af76169666ef4e5b496f5577eb'
WRITER_INPUT = '969b5cb9c7c43300237b041bfbee511aef88736768916ddd982dfc05a841c112'
WRITER_ARCHIVE = 'ce5fd301d7a644c549b516fffe039a9a24bc8585c2ae882c2aed1858e227de9d'
AREA_BUFFER_PARENT = OUT.parent / 'resource-core-hybrid-area-part-buffer-complete'
AREA_BUFFER_SHA = 'd2ce226d9dc8c021937bf01deeee883b13584ba277771bb6c6cab2c004fbab47'
AREA_BUFFER_INPUT = 'b46e11b7257080ac089d141f5b78e3e2f27176af6f93a39682bfb7bec5af1e8b'
AREA_BUFFER_ARCHIVE = '702bc4392725f3ecefdfa0b30b431aaa7aa73c8cf35aa7da18409cc4c494bdd7'
VOLUME_PARENT = OUT.parent / 'resource-core-hybrid-volume-material-on-area'
VOLUME_SHA = 'db8c09cd6d7b100d517a1db7efc32787a6297764012dec3157dc4de8b80feda9'
VOLUME_INPUT = '86ddb06756b57091bfac006168f78a7da80ad4382491dc6c7129ed1a6a5fbce4'
VOLUME_ARCHIVE = '6ef3844bca15f9b0caa229559e40194997d35821c2de9b95fb72679e977ae188'
DIRECT_PARENT = OUT.parent / 'resource-core-hybrid-direct-sampled-on-volume'
DIRECT_SHA = '8d5af794bcc21546fa9420e57172f14c98c11f27e6423f227bce75e3f47e068a'
DIRECT_INPUT = '4fb59ee61a6bcb9533c919bbc778a3bc798e25784d91c894746d3bdb51bd00f2'
DIRECT_ARCHIVE = 'af326e70f187de25f4297d64fe9c68f21bdbdf341006f0294ff0748137204d13'
RESULT_PARENT = OUT.parent / 'resource-core-hybrid-area-result-cadence'
RESULT_SHA = '6b9774fb85d940904f81ef0351fb441bc6dfe8aa5d29e3ab9e983f7836969d57'
RESULT_INPUT = 'c6fe3cc55ad8a7b41f89b18e262ddc23d449ded2108e80fe2a1bcb307376bee9'
RESULT_ARCHIVE = '52779c34ab4f9aa4a08dff9926342d30deb3785f73a1bad3b10510b01d6f8752'
DISPATCH_PARENT = OUT.parent / 'resource-core-hybrid-combined-on-cadence'
DISPATCH_SHA = '22325fd235ac3e16d777f51c33f49d83dd17e8992ee57749b245cbe4ffc039b8'
DISPATCH_INPUT = '2986211911bdbdf2030b7f8f49e9f0fce5465356c68b0fbfc54d5b57e9ab4b5a'
DISPATCH_ARCHIVE = 'b705e6cac345478cb5a51e3905754be180962ed50f025e0385d9f1c451217cd6'
STORAGE_PARENT = OUT.parent / 'resource-core-hybrid-dispatch-write-envelope'
STORAGE_SHA = '3aa5129be9247bcfec44f69e391e865bd8574315fb766f958ff94b002ad2751a'
STORAGE_INPUT = '34b02e8d44f938b65ce73340d36bf5f3dc0dd024c4b56beacf0afe0945311315'
STORAGE_ARCHIVE = '1c35f57e2190296a29b14906e72f7b386da87135969155197d1ff466c083a940'
EFFECT_PARENT = OUT.parent / 'resource-core-hybrid-storage-write-selection'
EFFECT_SHA = '39e2c2ac4ba3bf253cde92ab732b295eabd2666d7f3dd99c7077deb132212a66'
EFFECT_INPUT = '2ce9006bb626488a167eb27d5e6cd7b887298a12505a8770060f168c6780b6d2'
EFFECT_ARCHIVE = '41b26051df0d9ac47bc94a5ef4b6f6df82d7aaa4f49241a4aa895e8c9db4cd3c'
ORIGIN_PARENT = OUT.parent / 'resource-core-hybrid-effect-mapping-recheck'
ORIGIN_SHA = 'e813611ee59342f684236cf9cfd6bb879e5e02fd9ff222f0f0e4fde3aff0fd7f'
ORIGIN_INPUT = '70968622abf50b6bec18712507065bb3a0f3a81ca40ff42c8ddedb085a1b273c'
ORIGIN_ARCHIVE = '00823db6e3bbffc3515701605b1cde8131a5677e8295effcda932fd25d6e4367'
WARM_PARENT = OUT.parent / 'resource-core-hybrid-native-storage-origin'
WARM_SHA = 'b1571647708d072edf2889d90a8180a0d818f5d83ef27b7c4cabceb2076a3923'
WARM_INPUT = '7719a8297a9f7c3f1cfe210ec3e89ae4808324692fa6796d5fce5ad83ea043ac'
WARM_ARCHIVE = 'b54083db60a94d05b41fcc6fa884c77a94c19c55f54f38bf2ee07435b17c3728'
PART_PARENT = OUT.parent / 'resource-core-hybrid-prewarm-ownership'
PART_SHA = '79fab347efbc00a69affef4c8d4a2fba46ac5910fd0044b0a875ffddcb675ebd'
PART_INPUT = '0336cdb3801522b7f0c9e4f64463ef074e88ab17194116e9bebccedac66ad505'
PART_ARCHIVE = '46664b919ecea7ab8f60e310e12f964af0a0a1c89fa1345d45fef72a7b3c65bf'
CUSTODY_PARENT = OUT.parent / 'resource-core-hybrid-compute-part-residency'
CUSTODY_SHA = '4849956c867b8c8ef76a287469a0c3d28dcff03cda15a8eb5a85aac3c29120ec'
CUSTODY_INPUT = '99f230b574f35912ac9485cec91e08bc6774eb7f6d95b260161d77874480e5e1'
CUSTODY_ARCHIVE = 'a9672fafa425acb6e1242aadd1950977c54251be6a21e7ac1d8d7d63f20f6d6e'
FAST_PARENT = OUT.parent / 'resource-core-hybrid-d32-transfer-custody'
FAST_SHA = '972d3ee1f548959a2020f61be2406a1d43b8413073cef5a4c58f3b2f99f9c5c3'
FAST_INPUT = 'd98b73d0c17daee511a3559cf9c7b584c0c9eb9a9772e58703d280ea2d52367b'
FAST_ARCHIVE = 'c07e01feaf85bbd17fe9393e2f47ea23b11d16811a8b3c25a385806ea12294a7'
PRESSURE_PARENT = OUT.parent / 'resource-core-hybrid-graphics-fast-retirement'
PRESSURE_SHA = 'bf4f355f513b4caf6321a8e683c6e6e58578b132bdb35894007f01ff58f80f8d'
PRESSURE_INPUT = 'dbb953ef63c43c6c7fba82d1ea3e21216a7b3e721e605d8b1051763a94d2fa4f'
PRESSURE_ARCHIVE = '4f43f64f556aa77edfdbe7e2d34544dcc2c80394a217e2451daa46b0fd2c5e4b'
GRAPHICS_PARENT = OUT.parent / 'resource-core-hybrid-texture-pressure-service'
GRAPHICS_SHA = 'f9bd08dd419add3ef9f994be1738757605f59864595ae3c06bc1fc8f2b734916'
GRAPHICS_INPUT = '1a794a7b64eaa705bf8523335ba41fadd719b8da510571d08f836a4326062d7d'
GRAPHICS_ARCHIVE = '1364174522cc268696eba8bb70a8bca01bad3e29c5953ca47bfe6d4be79cdc0e'
CAP_PARENT = OUT.parent / 'resource-core-hybrid-graphics-pipeline-residency'
CAP_SHA = 'e502f73958050cd6183f82c25fbd8e477e0ee9853a2402ebfce1deb1c67d82b0'
CAP_INPUT = '8e538b26499e2d4eaba18bb9cfdb09bcbff4f4f1a2705593c4dec9e28cf14a99'
CAP_ARCHIVE = '0616afa7ea3ebb72193e1a2b379887a71ab65d264949265be4dd649f4fe40ce5'
PAIR_PARENT = OUT.parent / 'resource-core-hybrid-shared-retained-cap'
PAIR_SHA = '4525f7769e4a88ee6e03fbb86b07a2f0cea60c5615b44955461b323bd6b879bf'
PAIR_INPUT = '88b1fc91e88637e3c1be74369f9623b09f65c443075593cabea516c35d594b06'
PAIR_ARCHIVE = '77a87d35f6a773b4d8b609fb86f4ea1bf8a5f6f760f5bc5093850b964a1f496f'
OPAQUE_PARENT = OUT.parent / 'resource-core-hybrid-d32-copy-pair'
OPAQUE_SHA = 'f1d35c70d901547dd41701ea8c378d93a86303ba4064d1414c0f36213a160915'
OPAQUE_INPUT = 'dd202bc6935a91370b185adb90fb3af48fb9c838aacc26aef144fcc5f06449e9'
OPAQUE_ARCHIVE = 'a34b125901b4284a9609b4078f582d2db7ef0d3ad24cee074a524b2274c346b8'
DEPTH_PARENT = OUT.parent / 'resource-core-hybrid-d32-custody-fallback'
DEPTH_SHA = '07e70218276de750d73ab6148441a076a99a5ea8c8762a5a0f83f471160269e7'
DEPTH_INPUT = '3498ea7fde46f2b17291ecd2c7b845b83e58653d846afbb6bfb62c7bc7d6f125'
DEPTH_ARCHIVE = '4f682cd335483f66f2c383e4f4f8a0cdac6ecdad68e9dffc0d034573ec37ac43'
POOL_PARENT = OUT.parent / 'resource-core-hybrid-d32-descriptor-owner'
POOL_SHA = '36edb09351fae237b23af3a90cac66598c5cfdc5c4871e1d184a7cb4ebab4019'
POOL_INPUT = 'a74218707b4160bbe756b2578576b95cb3aeef239fdefe813b6a0b0332f13182'
POOL_ARCHIVE = '764138937d30ffa31301679c1b7a6ac51ba7e26ac88a3941e961f450e7911376'
TYPED_PARENT = OUT.parent / 'resource-core-hybrid-compat-pool-owner'
TYPED_SHA = '25c98b19a8cae6f3376330c7acd3baab045feee4d3062bfedd79f29ed645cb21'
TYPED_INPUT = 'a764b28f8070c15d3546c65be6cf99ba1bc26c2f170202c01afa0ecec4f23e48'
TYPED_ARCHIVE = '0922c63ca05aa5b508dc3beda04ddbb595e40292f333cd0cbe246561e918a05f'
IMMUTABLE_PARENT = OUT.parent / 'resource-core-hybrid-typed-storage-owner'
IMMUTABLE_SHA = 'ef39481eb9e142dd9c8c1526f5e809f0f1eb2f50a4c0f95aa654bf2c9dcf82dc'
IMMUTABLE_INPUT = '3bb6f192a786a3f19303bd00c769ec2e497961810e4e8e88a2ba4fd47a8f13fa'
IMMUTABLE_ARCHIVE = 'cf91f247d94aa0303850289a9329b1a42afcff79cafd8135b7fdca833b4d744c'
HISTORY_PARENT = OUT.parent / 'resource-core-hybrid-immutable-compat-pool'
HISTORY_SHA = '8664e22545487e966504bd27ef3cde943ae86eb451fa46bbc7d709301ac4610b'
HISTORY_INPUT = 'b1f0bb9b06f45a183bb10ea9eba915512f67a15eed8f5d44054459474ea74e31'
HISTORY_ARCHIVE = '5a1c6c3833c3d655ba3ce4187ff3f5b4534af66f0f847548f58340d467c120d1'
PROVEN_PARENT = OUT.parent / 'resource-core-hybrid-historical-table'
PROVEN_SHA = 'cec0c91e43f9dd3c9b710bdd62bcbad88e7c7004922768f2de285ffbb1dae492'
PROVEN_INPUT = 'ed9c54f20e3e3046e83bcddd1b531167dcab5df4bc643e5b873f906987e0fd1b'
PROVEN_ARCHIVE = '86f2331e3979b9b97e9bbd36884e5ccf1fcb4ba19fac041e596ee77669cd8a83'
KEY_CAPTURE_PARENT = OUT.parent / 'resource-core-hybrid-historical-table-proven'
KEY_CAPTURE_SHA = 'fd6a1262b81f3278659169c75239e40998a355c6ecaf7342cb6b874a060293ac'
FALLBACK_PARENT = OUT.parent / 'resource-core-hybrid-mesh-finite-writes-trace'
FALLBACK_SHA = '5e70ed1ee0e1e7c186c28152786486e975a676021a8a86d0b4bf5dd7c9e86377'
DESKTOP_PARENT = OUT.parent / 'resource-core-hybrid-player-fallback-log'
DESKTOP_SHA = '0065207baa1c687a629f2c172a07c81516aac86c5dd4d0eb0e5a5f89ba5896d4'
DESKTOP_INPUT = 'd7802064a3a045938e4a2c3d7711ff913748a0920d95a7a78cad20ca0b415d88'
DESKTOP_ARCHIVE = 'af7686c0ec660acf83c9ba680f4781cdd0b0acc77bb75f0411950e0298d641fc'
CURRENT_PARENT = OUT.parent / 'resource-core-hybrid-player-table-delta-flush'
CURRENT_SHA = 'ba4fed1aeddf34a268befb30c88728029e86ebb6efd3c08da557390966daaab2'
CURRENT_INPUT = '526662c1352f5beab7c85662ef4a467f0c0984027b3042387a92f88d43136f8c'
CURRENT_ARCHIVE = '79cbd1e391a25be8a7d8690adaabad61c84ebb908bca219e7055ce29936095c9'
OWNER_PARENT = OUT.parent / 'resource-core-hybrid-player-prefix-index'
OWNER_SHA = 'a7f4c4d503defc688cac93eac00da3deca65331e846009605f0ef7786b8dfcd1'
OWNER_INPUT = '2552b70be68083799c8087ad671e654d028a32eb3c8e45a0ef3efc31adc787c6'
OWNER_ARCHIVE = 'e0d6f1f7190321ed8ffaeefa03c0e2af76be1927003cbc8ae0ebbeeb1f2385a0'
ATTR_PARENT = OUT.parent / 'resource-core-hybrid-player-table-owner'
ATTR_SHA = '8afd53c04fbaf73583ad0f7c666c531c88f3f70df65f1dabae8054e2e772d737'
ATTR_INPUT = 'dedd0b9ab86fd7e9cbaf6068ad86e973ba1cf15976579b53331ebb53328d45a3'
ATTR_ARCHIVE = 'ee48f4edf17436416192be4b9ec3a1454f49529e87b6a2c175b5172c06231157'
CENSUS_PARENT = OUT.parent / 'resource-core-hybrid-player-replay-attribution'
CENSUS_SHA = 'd7b4a2238b9ba5399f0b4811626eb04fba978bfc0088d332e8531744294f8b56'
CENSUS_INPUT = '0e4e420c9bd7bc26d953da03fc160b68226dafa34f47b6027368c53d99115ff8'
CENSUS_ARCHIVE = '579676dc816cf459a526b0aaa4dbd879797cc35a919c89dbb96967bc9c368301'
PROOF_PARENT = OUT.parent / 'resource-core-hybrid-player-table-reuse-census'
PROOF_PARENT_SHA = 'f570764f978ea9c2f9b73d18c09ea05792a3e5e0a7c581e545ed81b2e29ff006'
PROOF_PARENT_INPUT = '0d2acb2df764bd280692d9b584ca02c40ef17bb6bd334466762c43ab1fd5e731'
PROOF_PARENT_ARCHIVE = 'e39d7bac61dd54ba2a4d4e76fc54b01ee49eb38e07d1212ed55b3d9f5d63cb2d'
CORRECTED_PARENT = OUT.parent / 'resource-core-hybrid-player-table-proof'
CORRECTED_SHA = 'e3e65652aed8c8dd6c0d059fe9ff7a31765f43ad9f2819f427373a88ff3a2e3f'
CORRECTED_INPUT = '9979002973a359df4e95b3f7a4a1a5cee5cb287c4e08a0a055ac43d20a790f8b'
CORRECTED_ARCHIVE = '04f99b0bb4079624528e0a035647c2d80e4b17fc2a225b8a33f7aa46277ebe05'
CAPTURE_PARENT = OUT.parent / 'resource-core-hybrid-player-replay-costs'
CAPTURE_SHA = '9e89bbd5405bde2a618c775f6b1da5909d4f7d3543485c0699b42cb5d4bc6dd8'
CAPTURE_INPUT = '402819f9df12d904bd53aa8146e9fbe7435af72e8eed30b34460fd4fffaeb13e'
CAPTURE_ARCHIVE = '33d419d15f398406c2286ac8b1bbbaf6f3a44d71afbb057660505f71cb928e1e'
PUBLISHED_PARENT = OUT.parent / 'resource-core-hybrid-player-clean-delta'
PUBLISHED_SHA = '3ed426a666b341373cdf36f717946c5d89a7202e587b97a8c7a37d00c68c7275'
PUBLISHED_INPUT = 'c9956777b51bd659ab3c058fcb9d8987426e34eb5d9999d0cf1a2e34b893f338'
PUBLISHED_ARCHIVE = '3725d86d39ea9179e5414afd45bb42b3d7501ccc349c30cf2f48ba455dea2c1b'
FIELD_PARENT = OUT.parent / 'resource-core-hybrid-player-retained-heap-fixed'
FIELD_SHA = '9066d7190693991a01e8e1cc36e7c951f363e94ee0d7960ad11a4c9413cf9023'
FIELD_INPUT = '34c00033e97595e96b1c0c1b6f32eb48c466c6d00abd32d32f447633a1123572'
FIELD_ARCHIVE = 'a0a8d7a4fc059147f2a4ffe468dd7092cf8f42ae2cf42504574f79b21f7e294b'
TAIL_PARENT = OUT.parent / 'resource-core-hybrid-player-tail-repair'
TAIL_SHA = '67b09af3105008f5003eb253316b8a4d4f0ab838f1920b67a396fd6833bf2b19'
TAIL_INPUT = 'd114fd90b9cc5150f64e825ecc83c2075901bfcbd63a39ee0668e896599b57d8'
TAIL_ARCHIVE = '282cbc2d0c77065b4642c5c4738f550887fa1be69981cf7b8a8f7c9232461d6f'
STOCK_PARENT = OUT.parent / 'resource-core-hybrid-player-partial-prefix'
STOCK_SHA = '43768105e587c3eaab57a121fe4bc30ed71d1e97b6a5b184d839f0e37b4abc31'
STOCK_INPUT = '3cb307db45f1d8fc2a1d917254419b90f52fa94b2c210bdf2145c814afdb89de'
STOCK_ARCHIVE = '3ea30696239b36c6b1582397d80069027cf49a09e1d2db32c8135cc997b360df'
BASELINE = OUT / 'baseline-43768105'
HYBRID_SHA = "7b916239161c4d87943d892858413502b03b781bce78f4f0a95e5e06f3a6a8c9"
HYBRID_MANIFEST_SHA = "d00769a7653dd23b2db66277ef3190773ca71de07c96200b90f40f04bdd8fd92"
HYBRID_ARCHIVE_SHA = "2aa37283970fe6fbc70163923396cdff92169dcbba2209868733d552c8de3c8b"
CENSUS_MANIFEST_SHA = "28cf8ec1319b0d1c55213771984d9eabc432d724b5a115add8df267e370e4d59"
CENSUS_INPUT_SHA = "8ec4e2d58ba918af9526ca5916b583f8dea8e00f7b96602ddd62c1fda6817918"
FEEDBACK_SHA = "96278e2b5d344c3e60094c9ee2c37baa7056243db0a5bdec701b3b2d9e3cd44b"
FEEDBACK_MANIFEST_SHA = "62cea632242267b6a9986c0fdcf65041b511237d16f7ec64c827a3a327d67f0f"
FEEDBACK_ARCHIVE_SHA = "9cabed777d132dd0cb7ccb124c9a1d0773856224cfcee39f3a10108054dbcc10"
SECOND_SHA = "8999cb761433c3c9f11f755fb0598ccd275910c581ff9638f88c68386a0757db"
SECOND_MANIFEST_SHA = "1051a2c581c3487e48f0280565ccf82194410ecaa82c6dec22aa308656c97b47"
SECOND_ARCHIVE_SHA = "af1419d95c2b54cdadce97593426ef5f10e09bb2917f4b4f56ebc52fda74da44"
THIRD_SHA = "43bd0dc103ac89e84429e35c95ccc3fadf03adc6d446914e2bb0d6e1b6ad4dea"
THIRD_MANIFEST_SHA = "118d86cd63e1b0643d605d27ea27f0385fae12be2a25320bf268e587554e1956"
THIRD_ARCHIVE_SHA = "29d5ad741f2a75e1d832afd9e0650401dfdba4d2b99bb3b59558b6828e66d638"
FOURTH_SHA = "d9321d3a8360a7db60120a3a082442f212ee3b4930be077a8536b4219aea41dc"
FOURTH_MANIFEST_SHA = "b09896c94ae5d9a9294cdbac2134855469ba858fba6c28fe3cd42a96320057ba"
FOURTH_ARCHIVE_SHA = "b542cf507d66f98b387a3c4cfa168ad21aa84f580ace7cfb56ae7119154dec3a"
PLACEMENT_SHA = "d0acfa133ba0b38a67cebc67f4e0459c65abe637b6338854e3b3c2097dcb715c"
PLACEMENT_MANIFEST_SHA = "c1002dfd83d58372f24f016472066527ade1d22202bd3ca06be7b3bcb7b1a49a"
PLACEMENT_ARCHIVE_SHA = "4665301253da0e95ca8759b1196503dea072bd60b80e565818fbc78f0d63a356"
CONVERTED_SHA = "c4e5dff38da70106f213a262739c879df0e01d4c099ec559daf4712687bfb596"
CONVERTED_MANIFEST_SHA = "c2d795b1d238bf3e68bab861dadd36bddc250a80eeb43d86229c8a46b3ab0d72"
CONVERTED_ARCHIVE_SHA = "599152c7741cc353ac689f1c06ca4ce79b3ff5e818dc562ddc4ea5aac0711ca7"
CONTENT_SHA = "ee6591985a2c023df252dbab7d10ad04423ee9bf699a0c3c27d258d433fa1cef"
CONTENT_MANIFEST_SHA = "aabe33f72ef7e122e56677d8a5786045466743bf55e2b417e9373b9d51649146"
CONTENT_ARCHIVE_SHA = "770606adf3584a68c4d1af119c0b62a2d30648d1e582e152f20d55054d02182a"
SAMPLER_SHA = "1b216c0de93ba450e699d3e372d77384b87f3b29ed5141b4d60eefccbddd2b30"
GPU_OUTPUT_SHA = "924c7b5b8fb2b3478736e39a0280af1587e88dc5bacf3db1b91929aab65b9048"
BUFFER_PARENT_SHA = "3daab4f4c9025a6904ccafc43855e6160803c1532318202cae3fd2beb3451722"
REGULAR_WIDEN_SHA = "b7affc9704bfd480ef41c9cc361202340b93df302f1f73949c33274d0c9614df"
REGULAR_MIRROR_SHA = "9e96cbdce575446a304fa1e3d4387da771e3db7139b85b05d1476060bd96e291"
PRESENT_SHA = "fea898a1bd75b309bdcaa2f6bbb171887742afc9c2bf2be27004150489d50db7"
ATTACHMENT_BASE_SHA = "bb4d5b32bada1072f3b2df980eba422da41c7554c7fb1c7d5c1d3fcd2a00b4f5"
ORDERED_ATTACHMENTS_SHA = "a6aaf771d833f150c706642cb13c05eaf32e3983ded5907339cdcda5a72b12d0"
NATIVE_ATTACHMENTS_SHA = "8fd8b16a942ef04ad98d94c2df649526a02370f36ecde70b00c2ebdf1a902391"
DEVICE_SHA = "08ae78f2eaed0fbc7ee72a61b5b99e7663696ca2eca3e0f3e443a804d09e2fa3"
PREVIOUS_SHA = "60e58dbbf16e7ca52022b628bfac5e01dc862aca375b563f18399ffc38b3ddb1"
SAMPLER_MANIFEST_SHA = "b4e784c4c17155d3f3b15b7fdd500b8873b8b59fc50a4d7c7daf8bc928f87855"
GPU_OUTPUT_MANIFEST_SHA = "ee2e3df399355f52552c20be571c8060fcadd7689e917a4318bbef00c6604e33"
BUFFER_PARENT_MANIFEST_SHA = "f2de5c50d0b94672ef5c8a967051ac5a86d4a289f054ce310793e2dc5ed7b6f9"
REGULAR_WIDEN_MANIFEST_SHA = "4747a029fd09e058db116e8b88660cbea2ac8ddefa99952ddb0082a39d8db3e9"
REGULAR_MIRROR_MANIFEST_SHA = "3b30120205ee8f7238d6e6afa350fd7a6e0a033d689f54355be1713fe72f2fbf"
PRESENT_MANIFEST_SHA = "9f387ef8b645c3a0737c6eec6c8035f486ecc4a2b943bad79afa850dd451460c"
ATTACHMENT_BASE_MANIFEST_SHA = "3a88f8b26ae301b9e358e85a82799b2b15714aa38ff4aa4e092014ce17fcfa41"
ORDERED_ATTACHMENTS_MANIFEST_SHA = "33a9c1f0ef140226a5fc3535bd628fba1a2f421a5086f918d72a3910425c9c33"
NATIVE_ATTACHMENTS_MANIFEST_SHA = "2ca488884392e80796e15e103a2db3920dff91eeac080e6577f5827d4b8b6095"
DEVICE_MANIFEST_SHA = "c6c8428b28213453d5cc85369de82f441912aaa481258f2f5119a4039c7fd6f9"
PREVIOUS_MANIFEST_SHA = "e2790bed0747a405a8375f404d7b9ab6d01827b88c7887cf1d17551f633bdbd3"
SAMPLER_ARCHIVE_SHA = "c4e6bffc45f4460abc764ac143d3204ecbffbceafb89df09f8d242d78bfdef91"
GPU_OUTPUT_ARCHIVE_SHA = "5a20fe099db7b8924160de125979eb6b69c1b6957039b97a409a15d194a20b82"
BUFFER_PARENT_ARCHIVE_SHA = "ca3825587fe6a9fdf941c3c9fe41b0f68c87c964324ba332f21a08297ae8f9de"
REGULAR_WIDEN_ARCHIVE_SHA = "31d7b35367facf6034f121ecf92b43072446c7ef920443a4f4785e7eec64859e"
REGULAR_MIRROR_ARCHIVE_SHA = "b1c718b79b487c4082c65f2293e1a269324276c7133d16dc0a486b27557ace50"
PRESENT_ARCHIVE_SHA = "f504cc5412c0e9c40ce5247822d51646f7e118b71f5d1188dd64bc868f027f34"
ATTACHMENT_BASE_ARCHIVE_SHA = "22ee57d1e1458cc7532e99938abb4739982b36e35847f874296639c475221a1e"
ORDERED_ATTACHMENTS_ARCHIVE_SHA = "2767e38244e89c2d3f07f579efde69f1a3605bbf91f05093c700217dbd471381"
NATIVE_ATTACHMENTS_ARCHIVE_SHA = "ef5265730b9f4579b5a930c3583eda30135fc904b59764d2e050d2475d3aa1b2"
DEVICE_ARCHIVE_SHA = "a931aa8dfdb4717591495f8c5c5df80803d2e69876da1eb9841fffb63cd62772"
PREVIOUS_ARCHIVE_SHA = "c56769a3bbb0aeeb4d9f9b57cb5b8e3a4bcad8edb67a4d48cc6a5fa4f021398d"
NATIVE_UNITS = {'vk_texture.c','vk_memory.c'}
OPTIONAL_UNITS = {'vk_exec_draw.c','resource_core_registry.c','fresh_deps.c','nvn_api_cmd.c','vk_exec.c', 'vk_texture.c', 'vk_exec_xfer.c', 'perf.c', 'vk_pipeline.c', 'resource_core_backing.c', 'memory.c'}
NATIVE_PRIVATE = {
    "runtime/vk_native_custody.h", "runtime/vk_native_custody_memory.inc",
    "runtime/vk.h", "runtime/vk_texture_uses.h", "runtime/vk_texture_lifetime.h",
    "runtime/spirv_pool_indirect.inc", "runtime/texture_indirect_arena.inc",
    'runtime/route_cadence.h', 'runtime/route_cadence.inc', 'runtime/fresh_deps.h', 'runtime/texture_table_watch.h', 'runtime/vk_exec.h', 'runtime/vk_cpu_sample_source.inc',
    "runtime/texture_table_reuse_census.inc",
    "runtime/mem_import_backing.inc", "runtime/replay_route_trace.h", "runtime/replay_route_impl.inc",
    'runtime/vk_fallback_report.h', 'runtime/vk_fallback_report.inc',
    "runtime/resource_core_effects.h",
    "runtime/vk_shader_buffer.inc",
    "runtime/vk_compute_storage_draw.inc",
    "runtime/depth_alias_observer.h", "runtime/depth_alias_observer.inc",
    "runtime/vk.h",
    'runtime/vk_native_image_plane_memory.inc',
    'runtime/vk_compute_storage_texture.inc',
    'runtime/vk_compute_storage_memory.inc',
    'runtime/resource_core_registry.h',
    'runtime/vk_native_image_plane.h',
    'runtime/vk_native_effects.h',
    'runtime/vk_native_effect_history.inc',
    'runtime/vk_compute_storage_texture.inc',
    'runtime/vk_texture_uses.h',
    'runtime/vk_native_effect_history.inc',
    'runtime/vk_native_effects.h',
    'runtime/vk_native_image_plane.h',
    'runtime/vk_native_image_plane_memory.inc',
    'runtime/vk_image_plane_draw.inc',
    'runtime/vk_native_writer_set.inc',
    'runtime/direct_native_draw.inc',
    'runtime/direct_sample_native.h',
    'runtime/native_sample_origin.inc',
    'runtime/resource_core_budget.h',
    'runtime/resource_core_registry.h',
    'runtime/selected_native_sample.inc',
    'runtime/texture_table_draw.inc',
    'runtime/texture_table_sample.inc',
    'runtime/texture_table_view_hold.inc',
    'runtime/vk_compute_storage_draw.inc',
    'runtime/vk_compute_storage_memory.inc',
    'runtime/vk_compute_storage_texture.inc',
    'runtime/vk_image_plane_draw.inc',
    'runtime/vk_native_custody_memory.inc',
    'runtime/vk_native_image_plane.h',
    'runtime/vk_native_image_plane_memory.inc',
    'runtime/vk_texture_allocation.h',
    'runtime/vk_texture_table.h',
    'runtime/vk_texture_uses.h',
    'resource_core_budget.h',
    'vk_texture_allocation.h',
    "runtime/vk_native_effect_history.inc", "runtime/vk_native_effects.h", "runtime/vk_native_image_plane.h", "runtime/vk_native_image_plane_memory.inc", "runtime/vk_texture_uses.h", "runtime/vk_native_writer_set.inc",
    "runtime/vk_bind_prepared.h", "runtime/vk_texture_uses.h",
    'runtime/vk_cpu_sample.h', 'runtime/vk_cpu_sample_draw.inc', 'runtime/vk_cpu_sample_source.inc', 'runtime/vk_texture_content.h', 'runtime/volume_observer.inc', 'runtime/volume_provider.inc',
    'runtime/resource_command_effects.h', 'runtime/resource_core_registry.h', 'runtime/vk.h', 'runtime/vk_texture_uses.h',
    'runtime/placed_lifecycle_observer.inc', 'runtime/resource_command_effects.h', 'runtime/resource_core_physical_guard.inc', 'runtime/resource_core_registry.h', 'runtime/vk_exec.h', 'runtime/vk_gpa.h', 'runtime/vk_gpa_native_footprint.inc', 'runtime/vk_native_custody_memory.inc', 'runtime/vk_native_image_plane.h', 'runtime/vk_native_image_plane_memory.inc', 'runtime/vk_native_writer_set.inc', 'runtime/vk_texture_uses.h',
    'runtime/vk_cache_file.h', 'runtime/vk_pipeline_cache_budget.inc',
    'runtime/vk_cpu_sample_source.inc', 'runtime/vk_texture_content.h', 'runtime/volume_observer.inc',
    'runtime/vk_converted_retry.inc', 'runtime/vk_cpu_sample.h', 'runtime/vk_cpu_sample_draw.inc', 'runtime/vk_cpu_sample_source.inc', 'runtime/vk_texture_content.h', 'runtime/vk_texture_layer_capture.h', 'runtime/vk_texture_layer_source.h', 'runtime/vk_texture_layer_upload.h',
    'runtime/mesh_arg_types.inc', 'runtime/mesh_argument_draw.inc', 'runtime/vk_native_effect_history.inc', 'runtime/vk_native_effects.h',
    'runtime/vk_copy_buffer_image.h', 'runtime/vk_copy_buffer_image_rows.inc', 'runtime/vk_texture_uses.h',
    'runtime/vk_copy_buffer_image.h', 'runtime/vk_copy_buffer_image_pitch.inc', 'runtime/vk_copy_buffer_image_rows.inc', 'runtime/vk_copy_buffer_image_snapshot.inc', 'runtime/vk_texture_uses.h',
    'runtime/vk_cpu_sample.h', 'runtime/vk_cpu_sample_draw.inc', 'runtime/vk_cpu_sample_source.inc', 'runtime/vk_texture_content.h',
    'runtime/vk_bind_prepared.h', 'runtime/vk_regular_buffer.h', 'runtime/vk_regular_device_buffer.h', 'runtime/vk_regular_device_draw.inc', 'runtime/vk_regular_device_memory.inc', 'runtime/vk_resolved_buffer_draw.inc',
    'runtime/vk_gpa.h', 'runtime/vk_gpa_native_footprint.inc', 'runtime/vk_gpa_table_binding.inc',
    'runtime/vk_gpa.h', 'runtime/vk_gpa_table_binding.inc', 'runtime/vk_regular_buffer.h',
    'runtime/resource_command_effects.h', 'runtime/vk_inline_uniform_draw.inc', 'runtime/vk_regular_buffer.h', 'runtime/vk_regular_device_buffer.h', 'runtime/vk_regular_device_draw.inc', 'runtime/vk_regular_device_memory.inc', 'runtime/vk_regular_device_result.inc', 'runtime/vk_texture_lifetime.h', 'runtime/vk_texture_uses.h',
    "runtime/nvn_sampler_publication.h", "runtime/nvn_sampler_publication.inc", "runtime/nvn_texture_pool_publication.h", "runtime/nvn_texture_pool_publication.inc", "runtime/resource_command_effects.h", "runtime/texture_pool_registration.h", "runtime/texture_table_draw.inc", "runtime/texture_table_mapping.h", "runtime/texture_table_marks.inc", "runtime/texture_table_members.inc", "runtime/texture_table_sample.inc", "runtime/texture_table_view_hold.inc", "runtime/texture_table_watch.h", "runtime/vk.h", "runtime/vk_cpu_sample_draw.inc", "runtime/vk_cpu_sample_source.inc", "runtime/vk_exec.h", "runtime/vk_native_custody.h", "runtime/vk_native_custody_memory.inc", "runtime/vk_native_output_texture.inc", "runtime/vk_present_source_texture.inc", "runtime/vk_sampler_publication.h", "runtime/vk_sampler_publication_draw.inc", "runtime/vk_texture_lifetime.h", "runtime/vk_texture_table.h", "runtime/vk_texture_uses.h",
    "runtime/texture_table_mapping.h",
    "runtime/nvn_api.h", "runtime/resource_command_effects.h", "runtime/vk.h", "runtime/vk_exec.h", "runtime/vk_sampler_publication.h", "runtime/vk_texture_lifetime.h",
    "runtime/nvn_sampler_publication.h",
    "runtime/nvn_sampler_publication.inc",
    "runtime/vk_cpu_sample_source.inc",
    "runtime/vk_sampler_publication_draw.inc",
    "runtime/vk_native_image_plane.h", "runtime/vk_native_image_plane_memory.inc",
    "runtime/vk_image_plane_draw.inc", "runtime/resource_core_registry.h", "runtime/resource_core_backing.h", "runtime/resource_core_observation.h",
    "runtime/tex.h", "runtime/vk_exec.h", "runtime/vk_cpu_sample_draw.inc",
    "runtime/vk_regular_buffer.h", "runtime/vk_regular_buffer_draw.inc",
    "runtime/resource_command_effects.h", "runtime/vk_texture_uses.h", "runtime/vk_native_custody.h", "runtime/vk_native_custody_draw.inc",
    "runtime/vk_native_custody_memory.inc", "runtime/vk_native_effects.h", "runtime/vk_native_effect_history.inc",
    "runtime/vk_gpu_output_observer.h", "runtime/vk_gpu_output_observer_draw.inc",
    "runtime/vk_gpu_output_observer_texture.inc", "runtime/vk_gpu_output_observer_batch.inc",
    "runtime/vk_sampler_pool_observer_pipeline.inc", "runtime/vk_pool_image_domain_observer.inc",
    "runtime/vk_native_output.h", "runtime/vk_native_output_draw.inc",
    "runtime/vk_native_output_texture.inc", "runtime/vk_native_output_read.inc", "runtime/vk_native_output_order.inc",
    "runtime/vk_bind_prepared.h",
}


def read_json(path):
    return json.loads(path.read_bytes())


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8", newline="\n")


def file_hash(path):
    with Path(path).open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def require(condition, message):
    if not condition:
        raise ValueError(message)


def check_hash(path, expected):
    require(Path(path).is_file() and file_hash(path) == expected, f"Input does not match its pin: {path}")


def check_hashes(inputs):
    for path, expected in inputs.items():
        check_hash(path, expected)


def materialize(path, data):
    if not path.is_file() or path.read_bytes() != data:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)


def read_response(path):
    lines = path.read_text(encoding="utf-8").splitlines()
    require(all(re.fullmatch(r'"[^"\r\n]+"', line) for line in lines), f"Unsupported object list: {path}")
    paths = [Path(line[1:-1]) for line in lines]
    require(len(paths) == len(set(paths)), f"Duplicate objects: {path}")
    return paths


def verify_hybrid():
    manifest = HYBRID / "input-manifest.json"
    check_hash(manifest, HYBRID_MANIFEST_SHA)
    hybrid = read_json(manifest)
    check_hash(HYBRID / "ocarina.exe", HYBRID_SHA)
    check_hash(HYBRID / "source-overlay.zip", HYBRID_ARCHIVE_SHA)
    check_hash(hybrid["parent_archive"], hybrid["parent_archive_sha256"])
    check_hash(HYBRID / "link.rsp", hybrid["link_response_sha256"])
    check_hash(CENSUS / "verified-build.json", CENSUS_MANIFEST_SHA)
    check_hash(SOURCE.parent / "input-manifest.json", CENSUS_INPUT_SHA)

    census = read_json(CENSUS / "verified-build.json")
    archived_inputs = read_json(SOURCE.parent / "input-manifest.json")["inputs"]
    require(census["baseline_link_inputs"] == hybrid["baseline_link_inputs"] and
            census["external"] == hybrid["generated_or_external_inputs"],
            "Hybrid and census disagree on archived link inputs")
    require(len(set(archived_inputs) - set(hybrid["stock_source_inputs"])) == 4 and
            set(hybrid["stock_source_inputs"]) <= set(archived_inputs), "Unexpected archived source inventory")

    allowed_objects = {Path(path): value for key in ("baseline_link_inputs", "recompiled_objects")
                       for path, value in hybrid[key].items()}
    ordered_objects = read_response(HYBRID / "link.rsp")
    linked = {str(path): allowed_objects[path] for path in ordered_objects}
    check_hashes(linked)
    check_hashes(hybrid["generated_or_external_inputs"])
    return hybrid, archived_inputs, ordered_objects, linked


def verify_previous(hybrid, linked, ordered, path, exe_sha, manifest_sha, archive_sha, prior_exe_sha):
    check_hash(path / "input-manifest.json", manifest_sha)
    check_hash(path / "source-overlay.zip", archive_sha)
    check_runnable(path, exe_sha)
    previous = read_json(path / "input-manifest.json")
    require(previous["baseline_link_inputs"] == linked and previous["parent_exe_sha256"] == prior_exe_sha,
            f"Checkpoint lineage did not match: {path}")
    check_hash(path / "link.rsp", previous["link_response_sha256"])
    previous_order = read_response(path / "link.rsp")
    recompiled = {Path(name): value for name, value in previous["recompiled_objects"].items()}
    replacements = {}
    added = []
    for name, built in previous["compile"].items():
        if name == "resource_core_backing.c" and path == PLACEMENT:
            appended = path / "objects" / "rt_resource_core_backing.o"
            require(path == PLACEMENT and appended in recompiled and appended not in ordered and
                    Path(built[built.index("-o") + 1]) == appended and
                    Path(built[-1]) == path / "inputs" / "runtime" / name,
                    "Placement did not append the expected exact backing implementation")
            check_hash(built[-1], previous["effective_source_inputs"]["runtime/" + name])
            added.append(appended)
            continue
        if name not in hybrid["compile"]:
            # Runtime units may be outside the original explicit compile inventory.
            require(name in {"resource_core_backing.c", "vk_contact.c", "vk_dlaa.c", "resource_core_registry.c", "resource_core_effects.c", "tex_deswizzle.c", "vk_device.c", "gfx_present.c", "vk_color.c", "vk_fsr.c", "vk_exec_xfer.c", "memory.c", "vk_memory.c", "vk_backend.c", "nvn_api_core.c", "vk_astc.c", "vk_sync.c", "vk_exec.c",
                             "nvn_api_obj.c", "nvn_api_cmd.c", "vk_pipeline.c", "resource_command_effects.c", "vk_usnap.c", "vk_crumbs.c", "vk_gpa.c", "vk_tonemap.c", "perf.c", "prof_win.c", "fresh_deps.c"},
                    f"No verified inherited command for {name}")
            ordinary = hybrid["compile"]["vk_texture.c"].copy()
            known_objects = [obj for obj in ordered if obj.name == ("rt_" + Path(name).stem + ".o")]
            built_source = path / "inputs/runtime" / name if name == "resource_core_backing.c" else SOURCE / "runtime" / name
            require(len(known_objects) == 1 and Path(built[-1]) == built_source,
                    "Inherited runtime source or original object name differs")
            ordinary[ordinary.index("-o") + 1] = str(known_objects[0])
            ordinary[-1] = str(SOURCE / "runtime" / name)
            hybrid["compile"][name] = ordinary
        template = hybrid["compile"][name]
        original = Path(template[template.index("-o") + 1])
        replacement = Path(built[built.index("-o") + 1])
        require(replacement.name == original.name and replacement in recompiled,
                f"Checkpoint object did not replace the same translation unit: {name}")
        template[template.index("-o") + 1] = str(replacement)
        replacements[original] = replacement
    require((len(added) == 1) == (path == PLACEMENT) and
            list(map(Path, previous.get("added_link_inputs", []))) == added and
            previous_order == [replacements.get(obj, obj) for obj in ordered] + added and
            set(recompiled) == set(replacements.values()) | set(added),
            f"Unexpected checkpoint object order: {path}")
    selected = {str(path): recompiled[path] if path in recompiled else linked[str(path)] for path in previous_order}
    check_hashes(selected)
    return previous, previous_order, selected


def stage_effective_baseline(hybrid, archived, previous):
    overrides = {"runtime/" + name: expected for name, expected in hybrid["source_overlay"].items()}
    require(overrides.keys() <= archived.keys(), "Hybrid override has no archived source")
    expected = {**archived, **overrides, **previous["source_overlay"]}
    require(expected == previous["effective_source_inputs"], "Parent source inventory could not be reconstructed")
    require(all(name in overrides or archived[name] == stock for name, stock in hybrid["stock_source_inputs"].items()),
            "Unexplained difference between stock and archived source")
    for name, digest in archived.items():
        check_hash(SOURCE / name, digest)
        if name in overrides:
            original = HYBRID / "inputs" / PurePosixPath(name).name
            check_hash(original, overrides[name])
        else:
            original = SOURCE / name
        if name not in previous["source_overlay"]:
            materialize(BASELINE / name, original.read_bytes())
            check_hash(BASELINE / name, expected[name])
    with ZipFile(STOCK_PARENT / "source-overlay.zip") as archive:
        for name, digest in previous["source_overlay"].items():
            data = archive.read(name)
            require(sha256(data).hexdigest() == digest, f"Parent overlay content has drifted: {name}")
            materialize(BASELINE / name, data)
            check_hash(BASELINE / name, expected[name])
    write_json(OUT / "baseline-inputs.json", {"exe_sha256": STOCK_SHA, "inputs": expected})
    return previous["source_overlay"], expected


def read_lane(hybrid, effective):
    lane = read_json(LANE_ROOT / "lane.json")
    require(lane.get("layout_changes") is False, "A layout change needs an explicit recompile plan")
    files = lane["files"]
    require(files and len(files) == len(set(files)), "Expected a nonempty list of unique lane files")
    actual = {path.relative_to(LANE_ROOT / "lane").as_posix() for path in (LANE_ROOT / "lane").rglob("*") if path.is_file()}
    require(actual == set(files), "Lane inputs differ from the declared list")
    payloads = {}
    for name in files:
        require(re.fullmatch(r"runtime/[A-Za-z0-9_]+\.(?:c|h|inc)", name), f"Unsupported lane file: {name}")
        filename = PurePosixPath(name).name
        if name.endswith(".c"):
            require(filename in (NATIVE_UNITS | OPTIONAL_UNITS) and name in effective,
                    f"No verified regular buffer compile plan for {name}")
        else:
            require(name not in effective or name in NATIVE_PRIVATE,
                    f"A shared header change needs an explicit recompile plan: {name}")
        data = (LANE_ROOT / "lane" / name).read_bytes()
        require(sha256(data).hexdigest() != effective.get(name), f"Unchanged lane input: {name}")
        payloads[name] = data
    touched = {PurePosixPath(name).name for name in files if name.endswith(".c")}
    if "runtime/vk_fallback_report.h" in payloads:
        touched.add("vk_exec_xfer.c")
    return lane, payloads, sorted(NATIVE_UNITS | touched)


def stage_overlay(baseline_overrides, lane_payloads):
    inputs = {name: (BASELINE / name).read_bytes() for name in baseline_overrides}
    inputs.update(lane_payloads)
    mapping = OUT / "overlay.json"
    roots = []
    for name, data in sorted(inputs.items()):
        path = OUT / "inputs" / name
        materialize(path, data)
        roots.append({"type": "file", "name": (SOURCE / name).as_posix(), "external-contents": path.as_posix()})
    write_json(mapping, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    return mapping, {name: sha256(data).hexdigest() for name, data in inputs.items()}


def compile_units(hybrid, units, mapping, ordered_objects, env, syntax_only=False):
    commands = {}
    replaces = {}
    objects = OUT / "objects"
    if not syntax_only:
        objects.mkdir(exist_ok=True)
    for name in units:
        command = hybrid["compile"][name].copy()
        overlay_slot = command.index("-ivfsoverlay") + 1
        output_slot = command.index("-o") + 1
        pinned_object = Path(command[output_slot])
        require(pinned_object in ordered_objects, f"The pinned compile output is not in the hybrid link: {pinned_object}")
        source = OUT / "inputs/runtime" / name if name == "resource_core_backing.c" else SOURCE / "runtime" / name
        require(Path(command[-1]) == source, f"Unexpected pinned compile source: {command[-1]}")
        output = objects / pinned_object.name
        command[overlay_slot] = str(mapping)
        if syntax_only:
            command[output_slot - 1:output_slot + 1] = ["-fsyntax-only"]
            command.remove("-c")
        else:
            command[output_slot] = str(output)
            command[1:1] = ["-MD", "-MF", str(output.with_suffix(".d")), "-MT", "dependencies"]
            replaces[pinned_object] = output
        commands[name] = command

    def compile_unit(command):
        subprocess.run(command, cwd=OUT, env=env, check=True)

    print(f"{'Checking' if syntax_only else 'Compiling'} {len(commands)} runtime units: {', '.join(commands)}", flush=True)
    with ThreadPoolExecutor(max_workers=2) as pool:
        list(pool.map(compile_unit, commands.values()))
    return commands, replaces


def read_dependencies(path):
    text = path.read_text(encoding="utf-8").replace("\\\n", "")
    require(text.startswith("dependencies:"), f"Unexpected compiler dependency output: {path}")
    # Clang's Windows depfile uses slash or backslash separators and escapes makefile whitespace.
    pending = text.removeprefix("dependencies:").strip().replace("$$", "$")
    for token in re.findall(r"(?:\\[ \t#]|[^\s])+", pending):
        yield Path(re.sub(r"\\([ \t#])", r"\1", token)).resolve()


def traced_links(trace):
    paths = {Path(line.strip()).resolve() for line in trace.read_text(encoding="utf-8").splitlines() if line.strip()}
    return {str(path): file_hash(path) for path in sorted(paths)}


def link_environment(hybrid):
    tool_bin = Path(hybrid["link"][0]).parent
    return dict(os.environ, PATH=str(tool_bin) + os.pathsep + os.environ.get("PATH", ""))


def pe_image_hash(path):
    with path.open("rb") as stream:
        stream.seek(0x3c)
        pe = struct.unpack("<I", stream.read(4))[0]
        require(pe + 24 < 4096, f"Unexpected PE layout: {path}")
        stream.seek(pe)
        signature, machine, count, _, _, _, optional_size, _ = struct.unpack("<IHHIIIHH", stream.read(24))
        require(signature == 0x4550 and machine == 0x8664, f"Expected a Windows x86-64 executable: {path}")
        stream.seek(pe + 24 + optional_size)
        exports = None
        for _ in range(count):
            name, _, _, _, raw, *_ = struct.unpack("<8sIIIIIIHHI", stream.read(40))
            if name == b".edata\0\0":
                exports = raw
        require(exports is not None and exports > pe, f"Expected an export directory: {path}")
        digest = sha256()
        stream.seek(0)
        position = 0
        # GNU ld recomputes the PE checksum as well as the COFF and export-directory timestamps.
        for cutoff in (pe + 8, pe + 24 + 64, exports + 4):
            remaining = cutoff - position
            while remaining:
                part = stream.read(min(remaining, 1024 * 1024))
                require(part, f"Truncated executable: {path}")
                digest.update(part)
                remaining -= len(part)
            stream.seek(4, os.SEEK_CUR)
            position = cutoff + 4
        while part := stream.read(1024 * 1024):
            digest.update(part)
        return digest.hexdigest()


def link_control(hybrid, ordered):
    control = OUT / "baseline-control"
    control.mkdir(exist_ok=True)
    temp = control / "ocarina.exe"
    trace = control / "link-trace.log"
    link_map = control / "ocarina.map"
    link = hybrid["link"].copy()
    link[link.index("-o") + 1] = str(temp)
    link = ["-Wl,-Map," + str(link_map) if arg.startswith("-Wl,-Map,") else arg for arg in link]
    link += ["-Wl,--no-insert-timestamp", "-Wl,--trace"]
    try:
        with trace.open("w", encoding="utf-8") as stream:
            subprocess.run(link, cwd=OUT, env=link_environment(hybrid), check=True, stdout=stream)
        normalized = pe_image_hash(temp)
        require(normalized == pe_image_hash(HYBRID / "ocarina.exe"), "Baseline relink changed the pinned image")
        selected = {path.resolve() for path in ordered}
        libraries = {name: digest for name, digest in traced_links(trace).items() if Path(name) not in selected}
        proof = {"pinned": HYBRID_SHA, "normalized_sha256": normalized, "relinked_sha256": file_hash(temp),
                 "additional_link_inputs": libraries, "command": link}
        write_json(OUT / "baseline-link-check.json", proof)
        print(f"Baseline relink matched apart from PE timestamps and checksum with {len(libraries)} toolchain inputs",
              flush=True)
    finally:
        temp.unlink(missing_ok=True)
        trace.unlink(missing_ok=True)
        link_map.unlink(missing_ok=True)
        control.rmdir()


def link_candidate(hybrid, ordered, replaces, env):
    response = OUT / "link.rsp"
    selected = [replaces.get(path, path) for path in ordered]
    response.write_text("\n".join(f'"{path.as_posix()}"' for path in selected) + "\n", encoding="utf-8")
    staged_exe = OUT / "objects" / "ocarina.exe"
    link_map = OUT / "ocarina.map"
    link = hybrid["link"].copy()
    link[link.index("-o") + 1] = str(staged_exe)
    link = ["@" + str(response) if item.startswith("@") else item for item in link]
    link = ["-Wl,-Map," + str(link_map) if item.startswith("-Wl,-Map,") else item for item in link]
    link += ["-Wl,--no-insert-timestamp", "-Wl,--trace"]
    print(f"Linking with {len(selected) - len(replaces)} verified hybrid objects", flush=True)
    with (OUT / "link-trace.log").open("w", encoding="utf-8") as trace:
        subprocess.run(link, cwd=OUT, env=env, check=True, stdout=trace)
    linked_map = link_map.read_text(encoding="utf-8", errors="replace").replace("\\", "/").lower()
    for original, replacement in replaces.items():
        require(replacement.as_posix().lower() in linked_map, f"Link map omitted rebuilt object: {replacement}")
        require(original.as_posix().lower() not in linked_map, f"Link map retained superseded object: {original}")
    traced = traced_links(OUT / "link-trace.log")
    selected_paths = {path.resolve() for path in selected}
    require(selected_paths <= set(map(Path, traced)), "Link trace omitted a selected object")
    return staged_exe, link, link_map, response, {name: value for name, value in traced.items()
                                                   if Path(name) not in selected_paths}


def stage_compile_templates(hybrid, units, ordered):
    for name in units:
        if name not in hybrid["compile"]:
            template = hybrid["compile"]["vk_texture.c"].copy()
            object_name = "rt_" + Path(name).stem + ".o"
            outputs = [path for path in ordered if path.name == object_name]
            require(len(outputs) == 1, f"No unique parent link object for {name}")
            template[template.index("-o") + 1] = str(outputs[0])
            template[-1] = str(SOURCE / "runtime" / name)
            hybrid["compile"][name] = template
    if "resource_core_backing.c" in units:
        # This linked unit was added to the effective source. Clang requires a
        # physical main input because the archived source has no such file.
        hybrid["compile"]["resource_core_backing.c"][-1] = str(OUT / "inputs/runtime/resource_core_backing.c")


def check_source(hybrid, ordered, baseline_overrides, effective):
    lane, payloads, units = read_lane(hybrid, effective)
    mapping, overlay = stage_overlay(baseline_overrides, payloads)
    stage_compile_templates(hybrid, units, ordered)
    commands, _ = compile_units(hybrid, units, mapping, ordered, link_environment(hybrid), syntax_only=True)
    check_runnable(STOCK_PARENT, STOCK_SHA)
    for name, digest in overlay.items():
        check_hash(OUT / "inputs" / name, digest)
    for name, payload in payloads.items():
        check_hash(LANE_ROOT / "lane" / name, sha256(payload).hexdigest())
    write_json(OUT / "source-check.json", {"parent": STOCK_SHA, "lane": lane,
               "lane_inputs": {name: sha256(payload).hexdigest() for name, payload in payloads.items()},
               "effective_source_inputs": {**effective, **overlay}, "syntax": commands})
    print("Candidate source checks passed against exact accepted parent inputs", flush=True)


def build(hybrid, archived, ordered, linked, baseline_overrides, effective):
    lane, payloads, units = read_lane(hybrid, effective)
    (OUT / "verified-build.json").unlink(missing_ok=True)
    (OUT / "checkpoint-verification.json").unlink(missing_ok=True)
    mapping, overlay_hashes = stage_overlay(baseline_overrides, payloads)
    tool_bin = Path(hybrid["link"][0]).parent
    env = link_environment(hybrid)
    control_path = OUT / "baseline-link-check.json"
    control = read_json(control_path)
    require(control["pinned"] == HYBRID_SHA and control["normalized_sha256"] == pe_image_hash(HYBRID / "ocarina.exe"),
            "Link control is for a different baseline")
    check_hashes(control["additional_link_inputs"])
    toolchain = {str(path): file_hash(path) for path in
                 (tool_bin / "clang.exe", tool_bin / "clang++.exe", tool_bin / "ld.exe")}
    stage_compile_templates(hybrid, units, ordered)
    commands, replaces = compile_units(hybrid, units, mapping, ordered, env)
    source_view = {(SOURCE / name).resolve(): OUT / "inputs" / name for name in overlay_hashes}
    deps = {}
    for obj in replaces.values():
        dependencies = sorted({source_view.get(path, path) for path in read_dependencies(obj.with_suffix(".d"))})
        deps[str(obj)] = {str(path): file_hash(path) for path in dependencies}
    used_inputs = {name for files in deps.values() for name in files}
    require(all(str(OUT / "inputs" / name) in used_inputs for name in payloads),
            "A declared lane file did not reach a rebuilt translation unit")
    recompiled = {str(path): file_hash(path) for path in replaces.values()}
    staged_exe, link, link_map, response, link_libraries = link_candidate(hybrid, ordered, replaces, env)
    require(link_libraries == control["additional_link_inputs"], "Candidate link changed toolchain inputs")

    check_hashes(linked)
    check_hashes(hybrid["generated_or_external_inputs"])
    check_hashes(recompiled)
    check_hashes(toolchain)
    for values in deps.values():
        check_hashes(values)
    for name, expected in archived.items():
        check_hash(SOURCE / name, expected)
    for name, value in overlay_hashes.items():
        check_hash(OUT / "inputs" / name, value)
    for name, payload in payloads.items():
        check_hash(LANE_ROOT / "lane" / name, sha256(payload).hexdigest())
    check_hash(HYBRID / "ocarina.exe", HYBRID_SHA)

    proof = {"variant": OUT.name, "version": hybrid["version"],
             "base": hybrid["base"], "head": hybrid["head"],
             "candidate_worktree_head": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=REPO,
                                                                text=True).strip(),
             "parent_exe_sha256": STOCK_SHA, "artifact_root": str(OUT),
             "live_game_evidence": None, "exe": str(OUT / "ocarina.exe"), "sha256": file_hash(staged_exe),
             "hybrid_input_manifest_sha256": HYBRID_MANIFEST_SHA, "parent_input_manifest_sha256": STOCK_INPUT,
             "archived_source_inputs": archived,
             "effective_source_inputs": {**effective, **overlay_hashes}, "source_overlay": overlay_hashes,
             "lane": lane, "lane_inputs": {name: sha256(payload).hexdigest() for name, payload in payloads.items()},
             "baseline_link_inputs": linked, "generated_or_external_inputs": hybrid["generated_or_external_inputs"],
             "compile_dependencies": deps, "recompiled_objects": recompiled, "compile": commands, "link": link,
             "toolchain": toolchain, "additional_link_inputs": link_libraries, "baseline_link_control": control,
             "link_response_sha256": file_hash(response), "link_map_sha256": file_hash(link_map),
             "link_trace_sha256": file_hash(OUT / "link-trace.log")}
    manifest_path = OUT / "input-manifest.json"
    write_json(manifest_path, proof)
    archive = OUT / "source-overlay.zip"
    with ZipFile(archive, "w", compression=ZIP_DEFLATED, compresslevel=5) as bundle:
        for name in sorted(overlay_hashes):
            bundle.write(OUT / "inputs" / name, name)
        for name in ("build_candidate.py", "input-manifest.json"):
            bundle.write(OUT / name, name)
        bundle.write(LANE_ROOT / "lane.json", "lane.json")
        if LANE_ROOT != OUT:
            bundle.write(LANE_ROOT / "composition.json", "composition.json")
    with ZipFile(archive) as bundle:
        require(bundle.testzip() is None, "Source archive is unreadable")
        for name, expected in overlay_hashes.items():
            require(sha256(bundle.read(name)).hexdigest() == expected, f"Source archive mismatch: {name}")

    executable = Path(proof["exe"])
    staged_exe.replace(executable)
    check_hash(executable, proof["sha256"])
    verified = {name: proof[name] for name in ("variant", "version", "head", "base", "parent_exe_sha256",
                                              "exe", "sha256", "artifact_root", "live_game_evidence")}
    verified.update(archive=str(archive), archive_sha256=file_hash(archive), exe_sha256=proof["sha256"],
                    input_manifest_sha256=file_hash(manifest_path))
    write_json(OUT / "verified-build.json", verified)
    write_json(OUT / "checkpoint-verification.json", verified)
    print(f"Verified candidate {proof['sha256']} at {executable}", flush=True)


def main():
    global LANE_ROOT
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--preflight", action="store_true", help="verify inputs and stage the effective baseline only")
    mode.add_argument("--source-check", action="store_true", help="verify the overlay and syntax-check without linking")
    mode.add_argument("--link-control", action="store_true", help="independently verify the pinned baseline relink")
    parser.add_argument("--integrated-lane", type=Path,
                        help="the checkpoint-owned immutable source assembly")
    args = parser.parse_args()
    if args.integrated_lane:
        LANE_ROOT = args.integrated_lane.resolve(strict=True)
        require(LANE_ROOT.parent == OUT / "integrated-inputs" and re.fullmatch(r"[0-9a-f]{16}", LANE_ROOT.name),
                "The integrated source assembly must be an exact stage-owned snapshot")
        composition = read_json(LANE_ROOT / "composition.json")
        for name, expected in composition["effective_lane_sha256"].items():
            check_hash(LANE_ROOT / "lane" / name, expected)
    hybrid, archived, ordered, linked = verify_hybrid()
    if args.link_control:
        link_control(hybrid, ordered)
    _, ordered, linked = verify_previous(hybrid, linked, ordered, FEEDBACK, FEEDBACK_SHA, FEEDBACK_MANIFEST_SHA,
                                         FEEDBACK_ARCHIVE_SHA, HYBRID_SHA)
    _, ordered, linked = verify_previous(hybrid, linked, ordered, SECOND, SECOND_SHA, SECOND_MANIFEST_SHA,
                                         SECOND_ARCHIVE_SHA, FEEDBACK_SHA)
    _, ordered, linked = verify_previous(hybrid, linked, ordered, THIRD, THIRD_SHA, THIRD_MANIFEST_SHA,
                                         THIRD_ARCHIVE_SHA, SECOND_SHA)
    _, ordered, linked = verify_previous(hybrid, linked, ordered, FOURTH, FOURTH_SHA, FOURTH_MANIFEST_SHA,
                                         FOURTH_ARCHIVE_SHA, THIRD_SHA)
    _, ordered, linked = verify_previous(hybrid, linked, ordered, PLACEMENT, PLACEMENT_SHA, PLACEMENT_MANIFEST_SHA,
                                         PLACEMENT_ARCHIVE_SHA, FOURTH_SHA)
    _, ordered, linked = verify_previous(hybrid, linked, ordered, CONVERTED, CONVERTED_SHA, CONVERTED_MANIFEST_SHA,
                                         CONVERTED_ARCHIVE_SHA, PLACEMENT_SHA)
    _, ordered, linked = verify_previous(hybrid, linked, ordered, CONTENT, CONTENT_SHA, CONTENT_MANIFEST_SHA,
                                         CONTENT_ARCHIVE_SHA, CONVERTED_SHA)
    _, ordered, linked = verify_previous(hybrid, linked, ordered, SAMPLER, SAMPLER_SHA, SAMPLER_MANIFEST_SHA,
                                         SAMPLER_ARCHIVE_SHA, CONTENT_SHA)
    _, ordered, linked = verify_previous(hybrid, linked, ordered, GPU_OUTPUT, GPU_OUTPUT_SHA, GPU_OUTPUT_MANIFEST_SHA,
                                         GPU_OUTPUT_ARCHIVE_SHA, SAMPLER_SHA)
    _, ordered, linked = verify_previous(hybrid, linked, ordered, BUFFER_PARENT, BUFFER_PARENT_SHA,
                                         BUFFER_PARENT_MANIFEST_SHA, BUFFER_PARENT_ARCHIVE_SHA, GPU_OUTPUT_SHA)
    _, ordered, linked = verify_previous(hybrid, linked, ordered, REGULAR_WIDEN, REGULAR_WIDEN_SHA,
                                         REGULAR_WIDEN_MANIFEST_SHA, REGULAR_WIDEN_ARCHIVE_SHA, BUFFER_PARENT_SHA)
    _, ordered, linked = verify_previous(hybrid, linked, ordered, REGULAR_MIRROR, REGULAR_MIRROR_SHA,
                                         REGULAR_MIRROR_MANIFEST_SHA, REGULAR_MIRROR_ARCHIVE_SHA, REGULAR_WIDEN_SHA)
    _, ordered, linked = verify_previous(hybrid, linked, ordered, PRESENT, PRESENT_SHA, PRESENT_MANIFEST_SHA,
                                         PRESENT_ARCHIVE_SHA, REGULAR_MIRROR_SHA)
    _, ordered, linked = verify_previous(hybrid, linked, ordered, ATTACHMENT_BASE, ATTACHMENT_BASE_SHA,
        ATTACHMENT_BASE_MANIFEST_SHA, ATTACHMENT_BASE_ARCHIVE_SHA, PRESENT_SHA)
    _, ordered, linked = verify_previous(hybrid, linked, ordered, ORDERED_ATTACHMENTS, ORDERED_ATTACHMENTS_SHA,
        ORDERED_ATTACHMENTS_MANIFEST_SHA, ORDERED_ATTACHMENTS_ARCHIVE_SHA, ATTACHMENT_BASE_SHA)
    _, ordered, linked = verify_previous(hybrid, linked, ordered, NATIVE_ATTACHMENTS, NATIVE_ATTACHMENTS_SHA,
                                       NATIVE_ATTACHMENTS_MANIFEST_SHA, NATIVE_ATTACHMENTS_ARCHIVE_SHA, ORDERED_ATTACHMENTS_SHA)
    _, ordered, linked = verify_previous(hybrid, linked, ordered, DEVICE, DEVICE_SHA, DEVICE_MANIFEST_SHA,
                                                DEVICE_ARCHIVE_SHA, NATIVE_ATTACHMENTS_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PREVIOUS, PREVIOUS_SHA, PREVIOUS_MANIFEST_SHA,
                                                PREVIOUS_ARCHIVE_SHA, DEVICE_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, SCENE_PARENT,
        SCENE_PARENT_SHA, SCENE_PARENT_INPUT, SCENE_PARENT_ARCHIVE, PREVIOUS_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, LATEST_PARENT,
        LATEST_SHA, LATEST_INPUT, LATEST_ARCHIVE, SCENE_PARENT_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, INLINE_PARENT,
        INLINE_SHA, INLINE_INPUT, INLINE_ARCHIVE, LATEST_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, FRONTIER_PARENT,
        FRONTIER_SHA, FRONTIER_INPUT, FRONTIER_ARCHIVE, INLINE_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, MIRROR_PARENT,
        MIRROR_SHA, MIRROR_INPUT, MIRROR_ARCHIVE, FRONTIER_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, GPA_PARENT,
        GPA_SHA, GPA_INPUT, GPA_ARCHIVE, MIRROR_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, FOOTPRINT_PARENT,
        FOOTPRINT_SHA, FOOTPRINT_INPUT, FOOTPRINT_ARCHIVE, GPA_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, BOUND_PARENT,
        BOUND_SHA, BOUND_INPUT, BOUND_ARCHIVE, FOOTPRINT_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, ARRAY_PARENT,
        ARRAY_SHA, ARRAY_INPUT, ARRAY_ARCHIVE, BOUND_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, TRANSFER_PARENT,
        TRANSFER_SHA, TRANSFER_INPUT, TRANSFER_ARCHIVE, ARRAY_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, READBACK_PARENT,
        READBACK_SHA, READBACK_INPUT, READBACK_ARCHIVE, TRANSFER_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, MESH_PARENT,
        MESH_SHA, MESH_INPUT, MESH_ARCHIVE, READBACK_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, SEGMENTS_PARENT,
        SEGMENTS_SHA, SEGMENTS_INPUT, SEGMENTS_ARCHIVE, MESH_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, RESIDENT_PARENT,
        RESIDENT_SHA, RESIDENT_INPUT, RESIDENT_ARCHIVE, SEGMENTS_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, RESIDUAL_PARENT,
        RESIDUAL_SHA, RESIDUAL_INPUT, RESIDUAL_ARCHIVE, RESIDENT_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, WRITER_PARENT,
        WRITER_SHA, WRITER_INPUT, WRITER_ARCHIVE, RESIDUAL_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, AREA_BUFFER_PARENT,
        AREA_BUFFER_SHA, AREA_BUFFER_INPUT, AREA_BUFFER_ARCHIVE, WRITER_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, VOLUME_PARENT,
        VOLUME_SHA, VOLUME_INPUT, VOLUME_ARCHIVE, AREA_BUFFER_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, DIRECT_PARENT,
        DIRECT_SHA, DIRECT_INPUT, DIRECT_ARCHIVE, VOLUME_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, RESULT_PARENT,
        RESULT_SHA, RESULT_INPUT, RESULT_ARCHIVE, DIRECT_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, DISPATCH_PARENT,
        DISPATCH_SHA, DISPATCH_INPUT, DISPATCH_ARCHIVE, RESULT_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, STORAGE_PARENT,
        STORAGE_SHA, STORAGE_INPUT, STORAGE_ARCHIVE, DISPATCH_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, EFFECT_PARENT,
        EFFECT_SHA, EFFECT_INPUT, EFFECT_ARCHIVE, STORAGE_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, ORIGIN_PARENT,
        ORIGIN_SHA, ORIGIN_INPUT, ORIGIN_ARCHIVE, EFFECT_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, WARM_PARENT,
        WARM_SHA, WARM_INPUT, WARM_ARCHIVE, ORIGIN_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PART_PARENT,
        PART_SHA, PART_INPUT, PART_ARCHIVE, WARM_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, CUSTODY_PARENT,
        CUSTODY_SHA, CUSTODY_INPUT, CUSTODY_ARCHIVE, PART_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, FAST_PARENT,
        FAST_SHA, FAST_INPUT, FAST_ARCHIVE, CUSTODY_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PRESSURE_PARENT,
        PRESSURE_SHA, PRESSURE_INPUT, PRESSURE_ARCHIVE, FAST_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, GRAPHICS_PARENT,
        GRAPHICS_SHA, GRAPHICS_INPUT, GRAPHICS_ARCHIVE, PRESSURE_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, CAP_PARENT,
        CAP_SHA, CAP_INPUT, CAP_ARCHIVE, GRAPHICS_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PAIR_PARENT,
        PAIR_SHA, PAIR_INPUT, PAIR_ARCHIVE, CAP_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, OPAQUE_PARENT,
        OPAQUE_SHA, OPAQUE_INPUT, OPAQUE_ARCHIVE, PAIR_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, DEPTH_PARENT,
        DEPTH_SHA, DEPTH_INPUT, DEPTH_ARCHIVE, OPAQUE_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, POOL_PARENT,
        POOL_SHA, POOL_INPUT, POOL_ARCHIVE, DEPTH_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, TYPED_PARENT,
        TYPED_SHA, TYPED_INPUT, TYPED_ARCHIVE, POOL_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, IMMUTABLE_PARENT,
        IMMUTABLE_SHA, IMMUTABLE_INPUT, IMMUTABLE_ARCHIVE, TYPED_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, HISTORY_PARENT,
        HISTORY_SHA, HISTORY_INPUT, HISTORY_ARCHIVE, IMMUTABLE_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PROVEN_PARENT,
        PROVEN_SHA, PROVEN_INPUT, PROVEN_ARCHIVE, HISTORY_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, KEY_CAPTURE_PARENT, KEY_CAPTURE_SHA, "eff9809db6edac8c3229710382e431764da40b38b4891562b3f3dd523eedfc39", "d2c0d5ed012e29c5d36eaa5071daa5a1dee358716b9514e7d37cc5f4bc9fc3b0", PROVEN_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, FALLBACK_PARENT, FALLBACK_SHA,
        "e8b360b0b91d3f541811452e8d9a532050fa9eece4cc72a43b856f74c0112b2c", "4a740eb6358101958e2c6699acfe9f69a139c1f4d698ee14864b8e6373fe658c", KEY_CAPTURE_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, DESKTOP_PARENT, DESKTOP_SHA,
        DESKTOP_INPUT, DESKTOP_ARCHIVE, FALLBACK_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, CURRENT_PARENT, CURRENT_SHA,
        CURRENT_INPUT, CURRENT_ARCHIVE, DESKTOP_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, OWNER_PARENT, OWNER_SHA,
        OWNER_INPUT, OWNER_ARCHIVE, CURRENT_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, ATTR_PARENT, ATTR_SHA,
        ATTR_INPUT, ATTR_ARCHIVE, OWNER_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, CENSUS_PARENT, CENSUS_SHA,
        CENSUS_INPUT, CENSUS_ARCHIVE, ATTR_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PROOF_PARENT, PROOF_PARENT_SHA,
        PROOF_PARENT_INPUT, PROOF_PARENT_ARCHIVE, CENSUS_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, CORRECTED_PARENT, CORRECTED_SHA,
        CORRECTED_INPUT, CORRECTED_ARCHIVE, PROOF_PARENT_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, CAPTURE_PARENT, CAPTURE_SHA,
        CAPTURE_INPUT, CAPTURE_ARCHIVE, CORRECTED_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PUBLISHED_PARENT, PUBLISHED_SHA,
        PUBLISHED_INPUT, PUBLISHED_ARCHIVE, CAPTURE_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, FIELD_PARENT, FIELD_SHA,
        FIELD_INPUT, FIELD_ARCHIVE, PUBLISHED_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, TAIL_PARENT, TAIL_SHA,
        TAIL_INPUT, TAIL_ARCHIVE, FIELD_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, STOCK_PARENT, STOCK_SHA,
        STOCK_INPUT, STOCK_ARCHIVE, TAIL_SHA)
    control = previous["baseline_link_control"]
    require(control["pinned"] == HYBRID_SHA and control["normalized_sha256"] == pe_image_hash(HYBRID / "ocarina.exe"),
            "Inherited baseline control is for a different executable")
    check_hashes(control["additional_link_inputs"])
    if not args.link_control:
        write_json(OUT / "baseline-link-check.json", control)
    overrides, effective = stage_effective_baseline(hybrid, archived, previous)
    print(f"Verified desktop baseline {STOCK_SHA[:8]} with {len(effective)} source inputs and "
          f"{len(ordered)} link objects", flush=True)
    if args.source_check:
        check_source(hybrid, ordered, overrides, effective)
    elif not args.preflight and not args.link_control:
        build(hybrid, archived, ordered, linked, overrides, effective)


if __name__ == "__main__":
    main()
