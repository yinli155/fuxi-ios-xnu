#ifndef INJECT_WEATHER_H
#define INJECT_WEATHER_H

/*
 * 当目标进程属于苹果天气相关进程（如 Weather / WeatherWidget / weatherd）时，
 * 初始化天气鉴权绕过、Open-Meteo 气象数据桥接以及网络连通性与诊断钩子。
 */
void hakios_weather_bridge_init(const char *progname);
void hakios_weather_net_init(const char *progname);
void hakios_media_kit_init(const char *progname);

#endif /* INJECT_WEATHER_H */
