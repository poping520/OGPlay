# 子模块：runtime/storage

宿主进程内存储服务，位于 integration 与 boundary 装配层之下。只依赖 VFS、base 和已准入宿主库，
不依赖 JNI、Java、boundary、integration 或 session。当前 OBB 服务职责与接口见 [obb](obb/MODULE.md)。
