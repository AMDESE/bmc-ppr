#include "bt_ppr.hpp"
#include "ppr_host_config.hpp"
#include "rt_ppr.hpp"

#include <cstdlib>
#include <fstream>
#include <nlohmann/json.hpp>
#include <thread>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

static boost::asio::io_context io;
std::shared_ptr<sdbusplus::asio::connection> conn;
void* base_addr;

void CreateConfigFile()
{

    struct stat buffer;
    const char* configFile = g_hostConfig.runtimeConfigFile.c_str();

    // Create PPR Config file
    if (stat(configFile, &buffer) != 0)
    {
        sd_journal_print(LOG_INFO, "New PPR Config file created: %s\n",
                         configFile);
        nlohmann::json jsonConfig = {
            {"oobPprEnable", false},
            {"RtToBt", true},
            {"BtSetToHard", false},
        };

        std::ofstream jsonWrite(configFile);
        jsonWrite << jsonConfig;
        jsonWrite.close();
    }
}

void CreatePprDir()
{
    int dir;
    struct stat buffer;

    if (stat(kPprDir.data(), &buffer) != 0)
    {
        // PPR Dir does not exist, create it
        dir = mkdir(kPprDir.data(), 0777);
        if (dir != 0)
        {
            sd_journal_print(LOG_ERR, "PPR directory not created\n");
        }
        else
        {
            sd_journal_print(LOG_INFO, "New PPR directory created\n");
        }
    }
}

void ReadHostQueue2()
{
    BootTimePprData* btPpr = NULL;
#ifdef BMC_DEV_IRQ
    int fd = -1;
    unsigned char buff[Q2_READ_CNT];
    ssize_t ret;
    const std::string& indexFile = g_hostConfig.indexFile;

    bool prevSignalled = false;

    sd_journal_print(LOG_INFO, " ReadHostQueue2 host %d: Start %s\n",
                     g_hostConfig.hostId, indexFile.c_str());

    while (1)
    {
        fd = open(indexFile.c_str(), O_RDWR, 0);
        if (fd < 0)
        {
            sd_journal_print(LOG_ERR,
                             " ReadHostQueue2 host %d: Failed to Open %s\n",
                             g_hostConfig.hostId, indexFile.c_str());
            exit(-1);
        }

        ret = read(fd, buff, Q2_READ_CNT);
        close(fd);

        if (ret < Q2_READ_CNT)
        {
            sd_journal_print(LOG_ERR,
                             " ReadHostQueue2: Read Failed with return %d \n",
                             (int)ret);
        }
        else
        {
            bool signalled =
                (buff[0] == Q2_BIOS_SIG) && (buff[1] == Q2_BIOS_SIG) &&
                (buff[2] == Q2_BIOS_SIG) && (buff[3] == Q2_BIOS_SIG);
            // Evaluate on every signalled read so a 0x80 handled via the
            // new-doorbell path is also marked handled (no duplicate poll).
            bool pending = signalled && isBiosRequestPending();
            bool startPoll = false;

            if (signalled != prevSignalled)
            {
                sd_journal_print(LOG_INFO,
                                 " ReadHostQueue2: Data changed 0x%x 0x%x "
                                 "0x%x 0x%x \n",
                                 buff[0], buff[1], buff[2], buff[3]);
            }

            if (signalled && !prevSignalled)
            {
                sd_journal_print(LOG_INFO,
                                 " ReadHostQueue2: new doorbell, start BT "
                                 "poll \n");
                startPoll = true;
            }
            else if (pending)
            {
                sd_journal_print(LOG_INFO,
                                 " ReadHostQueue2: new BIOS request in "
                                 "mailbox, start BT poll \n");
                startPoll = true;
            }

            prevSignalled = signalled;

            if (startPoll)
            {
                if (btPpr != NULL)
                    delete btPpr;
                // Blocks until the handshake finishes or MAX_RETRY is hit
                btPpr = new BootTimePprData();
            }
        }

        sleep(1);
    } // end of while
#else
    if (btPpr == NULL)
    {
        sd_journal_print(LOG_INFO, " ReadHostQueue2: start BT Poll \n");
        btPpr = new BootTimePprData();
    }
#endif
}

int main(int argc, char* argv[])
{
    // Host instance from the systemd template (%i); no argument means host0.
    int hostId = 0;
    if (argc > 1)
    {
        std::string arg = argv[1];
        if ((arg.size() != 1) || (arg[0] < '0') ||
            (arg[0] > ('0' + kPprMaxHostId)))
        {
            sd_journal_print(LOG_ERR, "amd-bmc-ppr: invalid host id '%s'\n",
                             argv[1]);
            return EXIT_FAILURE;
        }
        hostId = arg[0] - '0';
    }

    // read PPR configuration JSON file
    if (loadHostConfig(hostId) < 0)
    {
        return EXIT_FAILURE;
    }

    // connect to dbus
    conn = std::make_shared<sdbusplus::asio::connection>(io);

    commonPPR* globalBT = globalBT->getInstance();
    globalBT->initForHost(hostId, g_hostConfig.socNum, g_hostConfig.btJsonFile,
                          g_hostConfig.runtimeConfigFile);

    int ret = 0;

    sd_event* event = nullptr;

    CreatePprDir();
    CreateConfigFile();

    base_addr = initHostSharedMem(g_hostConfig.bmcDev);
    sd_journal_print(LOG_INFO, "PPR host %d: shared mem base %p\n", hostId,
                     base_addr);

    ret = sd_event_default(&event);
    if (ret < 0)
    {
        sd_journal_print(LOG_ERR, "Error creating a default sd_event handler");
        return ret;
    }

    // events
    EventPtr eventP{event};
    event = nullptr;

    sdbusplus::bus::bus bus = sdbusplus::bus::new_default();

    sdbusplus::server::manager_t m{bus, kPprObjectPath};

    bus.request_name(g_hostConfig.dbusServiceName.c_str());
    if (hostId == 0)
    {
        // Clients that are not host aware still use the unnumbered name.
        bus.request_name(kPprServiceBase);
    }

    childPprData RtPprData{bus, kPprObjectPath, eventP};

    sd_journal_print(LOG_INFO, "PPR host %d: D-Bus %s %s\n", hostId,
                     g_hostConfig.dbusServiceName.c_str(), kPprObjectPath);

    std::thread h2bQ2Thread(ReadHostQueue2);
    h2bQ2Thread.detach();

    try
    {
        bus.attach_event(eventP.get(), SD_EVENT_PRIORITY_NORMAL);
        ret = sd_event_loop(eventP.get());
        if (ret < 0)
        {
            sd_journal_print(LOG_ERR,
                             "Error occurred during the sd_event_loop, RET=%d",
                             ret);
        }
    }
    catch (std::exception& e)
    {
        sd_journal_print(LOG_ERR, "Error:%s", e.what());
        return -1;
    }
    return 0;
}
