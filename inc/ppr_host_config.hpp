#pragma once

#include <cstdint>
#include <string>

// Host instances (systemd xyz.openbmc_project.PostPackageRepair@<id>):
//   host0 : 1P / 2P, one daemon for the whole system
//   host1 : 2x1P P0 (APML socket 0, PCIe0 bmc-device0)
//   host2 : 2x1P P1 (APML socket 1, PCIe1 bmc-device1)
static constexpr int kPprMaxHostId = 2;
static constexpr auto kPprServiceBase = "xyz.openbmc_project.PostPackageRepair";
static constexpr auto kPprObjectPath = "/xyz/openbmc_project/PostPackageRepair";

struct PprHostConfig
{
    int hostId = 0;
    uint16_t socNum = 0;
    std::string bmcDev;
    std::string indexFile;
    std::string btJsonFile;
    std::string runtimeConfigFile;
    std::string dbusServiceName;
};

extern PprHostConfig g_hostConfig;

int loadHostConfig(int hostId);

void* initHostSharedMem(const std::string& bmcDev);
