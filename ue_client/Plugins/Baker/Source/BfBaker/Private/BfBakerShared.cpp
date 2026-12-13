// 命令行烘焙器和编辑器插件共享这些实现。转换坐标或修改文件格式时应改 tools/baker 的源文件，两边都会使用同一份算法。
// Compile the exact standalone library implementation in the UE Editor module.
// No duplicate coordinate/CRC/support algorithm, no linked platform DLL.
#include "baker_math_convert.cpp"
#include "building_support_solver.cpp"
#include "binary_writer.cpp"
#include "simmap_writer.cpp"
#include "simanim_writer.cpp"
