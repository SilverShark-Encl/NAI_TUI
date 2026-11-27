# 开发与验证

详细依赖、构建、测试和模块目标见 [BUILDING.md](BUILDING.md)。

修改 C++ 后执行：

```bash
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure
```

FTXUI 只能修改构建侧副本，保持 vendor 中固定源码原样。推理脚本源码位于 tools/seedvr2_worker.py，CMake 配置时复制到 .Data/System/Seedvr2/worker.py。

测试不得使用真实凭据或调用付费生成接口。新增网络协议测试应使用本地 mock；独立硬件测试需要单独准备环境与模型。
