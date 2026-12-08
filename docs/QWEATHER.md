# 墨水屏天气

从系统主页进入天气。总览展示实时气温、天气图标、当日最低与最高温、空气质量指数、24 小时预报和七日温度区间。逐小时预报每次显示 6 小时，在该区域左右滑动切换。详情展示体感温度、湿度、风速、降水概率、能见度、气压、日出和日落。

## 配置和风天气

1. 在电脑上生成专用于此设备的 Ed25519 密钥对。

   ```powershell
   openssl genpkey -algorithm ED25519 -out weather-private.pem
   openssl pkey -in weather-private.pem -pubout -out weather-public.pem
   ```

2. 在和风天气控制台创建 **JWT** 凭据并上传 `weather-public.pem`。记下凭据 ID、所属项目 ID，以及控制台设置中的开发者 ID 和 API Host。
3. 在设备上打开「设置 → 应用设置 → 天气」，输入 API Host、凭据 ID、开发者 ID、项目 ID 和私钥，点击保存。私钥输入框支持 `weather-private.pem` 里的单行 Base64 内容，也支持完整的 Ed25519 PKCS#8 PEM。
4. 回到天气，点「城市」后输入城市名称，从结果中选择区县。设备时间用于签发 JWT，需要准确。时钟尚未设置时，应用会尝试通过当前网络校时。

私钥保存在设备 NVS 中，界面以星号显示。恢复默认设置会清除天气凭据和已选城市。将公钥上传到和风天气控制台，私钥保留在设备及受控的本地备份中。

设备通过 HTTPS 请求和风天气专属域名。每组请求使用设备签发的短期 JWT，按当前网络设置选择 Wi-Fi 或 4G。天气数据暂存在内存中，重新打开时可先显示同一城市的上次预报。手动刷新会重新请求。界面里只保存用户选择的城市，城市搜索结果随页面释放。空气质量使用同一凭据读取实时 AQI，接口无数据时显示「空气 --」。

[和风天气 JWT 配置](https://dev.qweather.com/docs/configuration/authentication/) · [API Host](https://dev.qweather.com/docs/configuration/api-host/) · [天气接口](https://dev.qweather.com/docs/api/weather/)

## 资源来源

天气图标使用 QWeather Icons 1.8.0。位图可通过 `python tools/generate_weather_icons.py` 从本地资源重新生成。固件构建直接使用已生成的位图。图标授权见 `main/weather/QWeather-Icons-LICENSE`。

Ed25519 来自 Monocypher 4.0.3 的固定版本 `ab2b16d`，上游许可证保留在 `main/weather/vendor/monocypher/LICENCE.md`。[Monocypher 4.0.3](https://github.com/LoupVaillant/Monocypher/releases/tag/4.0.3)
