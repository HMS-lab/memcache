# 池化使能950DT和950PR的UB和UBoE

## 1. 前置条件

宿主机执行如下命令，关闭验签：

```bash
# Answer Y to all prompts after running this command.
for i in {0..7}; do npu-smi set -t custom-op-secverify-enable -i $i -d 1; done;

for i in {0..7}; do npu-smi set -t custom-op-secverify-mode -i $i -d 0; done;
```

## 2. 协议选择

### 在 950 Pod机型中

```toml
ock.mmc.local_service.protocol = device_urma
```

The agreement uses six exits.

### 在 950 Server机型中

```toml
ock.mmc.local_service.protocol = device_urma / device_uboe
```

- device_urma: Use eight exits of die0.
- device_uboe: Use one parameter facet of die1.

## FAQ

1. The reasoning is wrong:device_urma launch kernel AclrtSynchronizeStream failed, ret: 507018”。

    ![image.png](https://raw.gitcode.com/user-images/assets/7672915/5e10fbbf-71a7-4131-a113-296895fba2ab/image.png 'image.png')

    See the log log for this 1003 process, if the following error occurs:

    ```ini
    PrintAicpuErrorInfo:AI CPU kernel execution failed, device_id=1, stream_id=280, task_pos=0, fault op_name=, soName=libcann_hybm_kernel.so, funcName=HybmBatchWrite, kernelName=HybmBatchWrite
    ```

    This will be done before starting the reasoning process, manually importing a package of memfabric_hybrid:

    ```bash
    python -c "import memfabric_hybrid"
    ```
