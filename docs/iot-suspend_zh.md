# 挂起和恢复 IoT 服务

设备已经激活并调用 `tuya_iot_start()` 后，应用可以随时请求暂停 IoT 服务，无需让设备进入休眠。挂起期间保留现有的 `tuya_iot_client_t` 和配置，继续由同一个线程驱动 `tuya_iot_yield()`。是否关闭网络、是否休眠以及何时唤醒由应用决定。

| 阶段 | 应用需要做什么 |
| --- | --- |
| 请求挂起 | 先等关键上报的确认回调成功，再调用 `tuya_iot_suspend(&client)`。返回 `OPRT_OK` 后继续调用 `tuya_iot_yield(&client)`。 |
| 收到 `TUYA_EVENT_IOT_SUSPENDED` | IoT 已断开 MQTT、关闭独占的 LAN 循环，并暂停相关后台定时器。应用可以按平台要求关闭网络和安排休眠。 |
| 请求恢复 | 如果之前关闭了网络，先恢复平台网络功能。调用 `tuya_iot_resume(&client)`，继续驱动 `tuya_iot_yield(&client)`。无需再次调用 init 或 start。 |
| 收到 `TUYA_EVENT_IOT_RESUMED` | IoT Core 已恢复运行。这个事件不保证局域网可用或 MQTT 已连接。 |
| 收到 `TUYA_EVENT_MQTT_CONNECTED` | MQTT 已连上，可以上报。 |

## 请求、内部事件和完成通知

`tuya_iot_suspend()` 和 `tuya_iot_resume()` 提交异步请求，由 `tuya_iot_yield()` 执行状态切换。请求返回成功仅代表已接受。

如果挂起时 MQTT 尚未初始化，恢复后从原来的启动步骤继续。如果 MQTT 已经初始化，恢复后进入网络重连流程。

切换时，`core_event_publish()` 在调用线程中同步执行 `EVENT_IOT_SUSPEND` 或 `EVENT_IOT_RESUME` 的订阅回调。回调持有该事件的互斥锁，只做本模块的定时器和延迟任务管理。不要在回调中等待后台任务、重复发布同一事件，或修改该事件的订阅。

如果某个订阅回调失败，后续回调仍会执行。`tuya_iot_yield()` 返回第一个错误码，本轮不会向应用发出挂起或恢复完成通知。继续调用 yield 会重新发布该事件，常驻订阅回调需要支持重复执行。发生错误时，部分模块可能已经切换状态。

局域网控制是可选功能。默认情况下，Core 在设备启动或激活、恢复运行时尝试启动 LAN。失败时记录日志，MQTT 连接成功时再尝试，不影响 IoT 恢复通知。应用需要确认 LAN 启动结果时，可以直接检查 `tuya_lan_enable()` 的返回值。

仅使用蜂窝网络的 Cat 1 等产品可以设置 `-DCONFIG_DISABLE_LAN_AUTO_START=ON`，关闭上述自动启动行为。该选项保留 LAN 接口和其他服务使用的共享套接字循环。

应用使用 `TUYA_EVENT_IOT_SUSPENDED` 和 `TUYA_EVENT_IOT_RESUMED` 判断完成。状态机直接在 yield 线程调用应用的 `event_handler`。内部挂起事件发布后，LAN 线程可能还在退出，此时仍需继续调用 yield。

需要等待完成通知的应用应在初始化时设置 `event_handler`。未设置回调时，状态切换仍会执行，但应用收不到完成通知。单线程应用如果在挂起完成后继续调用 yield，会阻塞等待其他线程唤醒。

同一次切换中，重复提交成功的同类请求只会收到一次完成通知。完成回调中可以直接请求下一次挂起或恢复，由后续 yield 执行。恢复过程中，如果 stop 或 reset 在状态切换完成前打断恢复，本轮不会发出 `TUYA_EVENT_IOT_RESUMED`。

## 如何驱动 yield

- **单线程应用**在事件回调里记录挂起完成标志，让本轮 yield 返回。收到挂起完成事件后暂停调用 yield，唤醒后先调用 resume，再继续调用 yield。
- **独立 IoT 线程**可以保持原有的 yield 循环。挂起完成后，下一次 yield 会阻塞等待。由其他任务调用 resume、stop 或 reset 唤醒它。销毁客户端前应先停止并等待 IoT 线程退出。
- 可以在事件回调里提交挂起请求。回调应及时返回，避免在回调里等待挂起完成或递归调用 yield。

## 使用边界

- 配网、重置、OTA 升级、BLE 配对或已配对连接、其他服务占用 LAN 循环时，挂起请求可能返回 `OPRT_RESOURCE_NOT_READY`。挂起完成前调用 resume 也会返回该错误。
- 正在执行的网络调用、后台任务和 LAN 循环退出都可能延长挂起时间。检查接口和 yield 的返回值，未收到挂起完成事件时保持网络可用。挂起过程中调用 stop 或 reset 会取消本次挂起。
- 挂起期间没有 MQTT 心跳或云端下行，也不执行设备定时任务。挂起前未确认的 QoS 1 发布可能以 `OPRT_COM_ERROR` 回调。恢复后沿用现有的 MQTT 心跳和轮询设置。
- 应用自行管理 Agent、平台网络、电源和唤醒源。掉电或丢失 RAM 后按正常启动流程初始化。

## Linux 离线测试

在仓库根目录执行以下命令。测试使用模拟传输和定时器，无需设备或云端连接。加上 `-DCONFIG_ENABLE_BLUETOOTH=ON` 后，测试会使用实际的 BLE 管理器和模拟蓝牙适配器，检查挂起中断后监控定时器能否恢复。

```sh
cmake -S tests/iot -B /tmp/tuya-iot-test -DCONFIG_ENABLE_DEVICE_TIMER=ON
cmake --build /tmp/tuya-iot-test -j
ctest --test-dir /tmp/tuya-iot-test --output-on-failure
```
