# BossKibo

首领巡回：按顺序传送到萌芽谷、芙丽斯城的首领刷新点，捕捉勾选的特殊类型（异色、闪光、星彩等）首领，击杀其余首领（含阿玛尔蒂亚、柯瑞夏等稀有首领），两张地图跑完算一轮，按设定轮数重复（默认 5 轮）。

与 RouteCapture 共用源码（作者 Sakuya），以 `AZUR_BOSS_KIBO` 单独构建，窗口与设置互相独立，许可 AGPL-3.0-only。首领点来自 RouteCapture 的点位资料；每轮开始时读取游戏地图服务（`MapService` 的 FixedEnemies／AffixBoss 对象与 `TDWorldSpawner.spawnerReborn`），跳过尚未刷新的首领，补上点位资料里没有的首领点（例如凶兽首领）和当日刷新的首领。
