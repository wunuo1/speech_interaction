#pragma once

/** 命令行界面：用法说明、采集设备罗列。 */
namespace speech_agent_all {

void PrintUsage(const char* argv0);

/** 列出可用的 ALSA 采集设备（--list-devices） */
void ListCaptureDevices();

}  // namespace speech_agent_all
