# 多Python环境混用memcache与memfabric

## 问题现象

环境中有多个Python环境时混用memcache和memfabric，导致推理框架服务无法拉起或者存取失败。报类似下列的错误：

```output
unpack response body failed, result: -1
```

或者打印的so library版本与安装的memcache和memfabric不匹配：

```output
hybm init successfully,  library version: xxx
```

## 问题根因

此问题是因为推理框架使用的Python版本和export LD_LIBRARY_PATH指定的memcache和memfabric的路径不一致，导致无法拉起或者存取失败。

## 解决方案

检查安装的memcache和memfabric版本和export LD_LIBRARY_PATH指定的memcache和memfabric的路径是否一致，同时检查推理框架脚本和memcache metaservice启动脚本。
不一致则改成相同的版本。
