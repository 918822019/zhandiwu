#include "Modules/ModuleManager.h"

// 引擎负责程序入口。加载 BfClient 时，这个宏注册游戏主模块；进入关卡后由配置指定的 GameMode 安排角色和界面。
// 模块可以理解为一起编译和加载的一组代码。这里沿用 UE 的默认启动流程，
// 所以追踪“进入关卡后谁创建玩家”时可以直接从 BfShellGameMode.cpp 读起。
IMPLEMENT_PRIMARY_GAME_MODULE(FDefaultGameModuleImpl, BfClient, "BfClient");
