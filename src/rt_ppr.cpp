// Copyright (c) 2023 AMD Inc.
// SPDX-License-Identifier: Apache-2.0
//
// RtPprManager â€” Runtime Soft PPR for bmc-ppr
//
// Watches RAS_WATCH_DIR for *_rtppr.json files written by amd-bmc-ras,
// sends repair data to the CPU via APML mailbox, polls for the result,
// writes *_rtppr_status.json, and logs each repair in the IPMI SEL.

#include "rt_ppr.hpp"

#include <cctype>
#include <optional>
#include <tuple>
#include <variant>

using json = nlohmann::json;

namespace
{

// Unified SEL record (IPMI Add SEL Entry, 16 bytes): record ID (2, assigned
// by the SEL), record type 0xFB, 13 bytes of OEM data. OEM data byte 0 is
// the GeneralInfo, bytes 1-4 are left 0 as the BIOS does.
constexpr uint8_t unifiedSelRecordType = 0xFB;
constexpr uint8_t memEventGeneralInfo  = 0x2A; // MemEvent
constexpr uint8_t pprEventGeneralInfo  = 0x2D; // PPREvent
constexpr uint8_t memEventTypePpr      = 0x00;
constexpr uint8_t pprTimeRuntime       = 0x02;
constexpr uint8_t pprEventSoftPpr      = 0x01;
constexpr uint8_t unknownField         = 0xFF;

using UnifiedSelData = std::array<uint8_t, 13>;

struct DimmLocation
{
    uint8_t socket{0};
    uint8_t channel{unknownField};
    uint8_t slot{unknownField};
};

// DIMM label "<...>DIMM_<L><N>" (e.g. "MB_DIMM_A7"): the SEL decoder prints
// the label as {'A','C','B','D'}[socket * 2 + slot] followed by the channel.
std::optional<DimmLocation> parseDimmLabel(const std::string& fruText)
{
    const auto pos = fruText.rfind("DIMM_");
    if (pos == std::string::npos || pos + 6 > fruText.size())
    {
        return std::nullopt;
    }
    constexpr std::string_view labels = "ACBD";
    const auto idx = labels.find(fruText[pos + 5]);
    if (idx == std::string_view::npos)
    {
        return std::nullopt;
    }
    unsigned channel = 0;
    size_t   digits  = 0;
    for (size_t i = pos + 6; i < fruText.size() &&
                             std::isdigit(static_cast<unsigned char>(fruText[i]));
         ++i, ++digits)
    {
        channel = channel * 10 + static_cast<unsigned>(fruText[i] - '0');
    }
    if (digits == 0 || channel > 0xF)
    {
        return std::nullopt;
    }
    return DimmLocation{static_cast<uint8_t>(idx / 2),
                        static_cast<uint8_t>(channel),
                        static_cast<uint8_t>(idx % 2)};
}

// Add a Unified SEL record through ipmid (NetFn Storage, Add SEL Entry), the
// same path as a record sent by the BIOS, so it is stored in the IPMI SEL and
// decoded into the event log like the BIOS records.
bool addUnifiedSel(sdbusplus::bus_t& bus, const UnifiedSelData& oemData)
{
    constexpr uint8_t netFnStorage = 0x0A;
    constexpr uint8_t cmdAddSel    = 0x44;

    std::vector<uint8_t> record{0x00, 0x00, unifiedSelRecordType};
    record.insert(record.end(), oemData.begin(), oemData.end());

    try
    {
        auto method = bus.new_method_call(
            "xyz.openbmc_project.Ipmi.Host", "/xyz/openbmc_project/Ipmi",
            "xyz.openbmc_project.Ipmi.Server", "execute");
        std::map<std::string, std::variant<int>> options;
        method.append(netFnStorage, uint8_t{0}, cmdAddSel, record, options);

        auto reply = bus.call(method, std::chrono::seconds(5));
        // execute returns one struct (yyyyay): netfn, lun, cmd, completion
        // code, response data (the new record ID)
        std::tuple<uint8_t, uint8_t, uint8_t, uint8_t, std::vector<uint8_t>>
            response;
        reply.read(response);
        const uint8_t cc = std::get<3>(response);
        if (cc != 0)
        {
            lg2::error("[RtPPR] Add SEL Entry failed: cc=0x{CC}", "CC",
                       lg2::hex, cc);
            return false;
        }
    }
    catch (const std::exception& e)
    {
        lg2::error("[RtPPR] Add SEL Entry failed: {ERROR}", "ERROR", e.what());
        return false;
    }
    return true;
}

} // namespace

RtPprManager::RtPprManager(const std::string& watchDir,
                            const std::string& configFile) :
    m_watchDir(watchDir)
{
    // Normalise: strip trailing slash
    while (m_watchDir.size() > 1 && m_watchDir.back() == '/')
        m_watchDir.pop_back();
    loadConfig(configFile);
}

bool RtPprManager::loadConfig(const std::string& configFile)
{
    std::ifstream f(configFile);
    if (!f.is_open())
    {
        lg2::warning("RtPprManager: cannot open config {FILE}, using defaults",
                     "FILE", configFile);
        return false;
    }
    try
    {
        json cfg                  = json::parse(f);
        m_maxRetries              = cfg.value("MaxRetries",          m_maxRetries);
        m_retryDelayUs            = cfg.value("RetryDelayUs",        m_retryDelayUs);
        m_statusPollTimeoutMs     = cfg.value("StatusPollTimeoutMs", m_statusPollTimeoutMs);
    }
    catch (const json::exception& e)
    {
        lg2::warning("RtPprManager: failed to parse config {FILE}: {MSG}",
                     "FILE", configFile, "MSG", e.what());
        return false;
    }
    lg2::info("RtPprManager: config loaded MaxRetries={R} RetryDelayUs={D} "
              "StatusPollTimeoutMs={T}",
              "R", m_maxRetries, "D", m_retryDelayUs, "T",
              m_statusPollTimeoutMs);
    return true;
}

void RtPprManager::run()
{
    scanExistingFiles();

    int inotifyFd = inotify_init1(IN_CLOEXEC);
    if (inotifyFd < 0)
    {
        throw std::runtime_error(
            std::string("RtPprManager: inotify_init1 failed: ") + strerror(errno));
    }

    std::error_code ec;
    fs::create_directories(m_watchDir, ec);

    int wd = inotify_add_watch(inotifyFd, m_watchDir.c_str(), IN_CLOSE_WRITE);
    if (wd < 0)
    {
        close(inotifyFd);
        throw std::runtime_error(
            std::string("RtPprManager: inotify_add_watch failed on ") +
            m_watchDir + ": " + strerror(errno));
    }

    lg2::info("RtPprManager: watching {DIR} for *_rtppr.json files",
              "DIR", m_watchDir);

    constexpr size_t BUF_SIZE = 4096;
    char buf[BUF_SIZE]
        __attribute__((aligned(__alignof__(struct inotify_event))));

    while (true)
    {
        ssize_t len = read(inotifyFd, buf, BUF_SIZE);
        if (len < 0)
        {
            if (errno == EINTR)
                continue;
            throw std::runtime_error(
                std::string("RtPprManager: inotify read failed: ") + strerror(errno));
        }

        for (char* p = buf; p < buf + len;)
        {
            auto* ev = reinterpret_cast<struct inotify_event*>(p);
            if ((ev->len > 0) && (ev->mask & IN_CLOSE_WRITE))
            {
                std::string name{ev->name};
                if (name.size() > 11 &&
                    name.compare(name.size() - 11, 11, "_rtppr.json") == 0)
                {
                    processFile(fs::path(m_watchDir) / name);
                }
            }
            p += sizeof(struct inotify_event) + ev->len;
        }
    }
}

void RtPprManager::scanExistingFiles()
{
    std::error_code ec;
    if (!fs::exists(m_watchDir, ec))
    {
        lg2::info("RtPprManager: watch dir {DIR} does not exist yet, skipping scan",
                  "DIR", m_watchDir);
        return;
    }

    for (const auto& entry : fs::directory_iterator(m_watchDir, ec))
    {
        const std::string name = entry.path().filename().string();
        if (name.size() <= 11 ||
            name.compare(name.size() - 11, 11, "_rtppr.json") != 0)
            continue;

        fs::path statusPath =
            entry.path().parent_path() /
            (name.substr(0, name.size() - 5) + "_status.json");

        if (fs::exists(statusPath))
        {
            lg2::info("RtPprManager: skipping already-processed {FILE}",
                      "FILE", name);
            continue;
        }

        lg2::info("RtPprManager: processing unhandled file on startup: {FILE}",
                  "FILE", name);
        processFile(entry.path());
    }
}

void RtPprManager::processFile(const fs::path& rtpprPath)
{
    lg2::info("[RtPPR] BEGIN processFile: {FILE}",
              "FILE", rtpprPath.filename().string());

    std::vector<RtPprEntry> entries;
    if (!parseRtPprJson(rtpprPath, entries))
    {
        lg2::error("[RtPPR] Failed to parse {FILE}, skipping",
                   "FILE", rtpprPath.string());
        return;
    }

    if (markSkippedEntries(entries) == entries.size())
    {
        lg2::info("[RtPPR] nothing to send for {FILE}",
                  "FILE", rtpprPath.filename().string());
        // A rewrite of a file whose repairs were all sent recently: keep the
        // status file of that send (its PASS/FAIL results) if it exists.
        const std::string name = rtpprPath.filename().string();
        const fs::path statusPath =
            rtpprPath.parent_path() /
            (name.substr(0, name.size() - 5) + "_status.json");
        const bool allDuplicate = std::all_of(
            entries.begin(), entries.end(), [](const RtPprEntry& e) {
                return e.skipReason == "SKIPPED_DUPLICATE";
            });
        if (!(allDuplicate && fs::exists(statusPath)))
        {
            writeStatusFile(rtpprPath, entries);
        }
        return;
    }

    // Send only the remaining entries, numbered 0..n-1 for the mailbox
    std::vector<RtPprEntry> toSend;
    std::vector<size_t>     sentIndex;
    for (size_t i = 0; i < entries.size(); ++i)
    {
        if (entries[i].skipReason.empty())
        {
            toSend.push_back(entries[i]);
            toSend.back().repairEntryNum =
                static_cast<uint32_t>(toSend.size() - 1);
            sentIndex.push_back(i);
        }
    }

    const bool sent = sendRepairData(toSend);
    if (!sent)
    {
        lg2::error("[RtPPR] sendRepairData failed for {FILE} â€” writing status anyway",
                   "FILE", rtpprPath.filename().string());
    }
    else
    {
        for (const auto& e : toSend)
        {
            logPprSel(e, PprSelResult::request);
        }
    }

    pollRepairStatus(toSend);

    // A repair the CPU did not confirm (send failed, or no result before the
    // poll timeout) is reported as failed: it is not known to be done.
    for (const auto& e : toSend)
    {
        logPprSel(e, (sent && e.repairResult == PPR_STATUS_REPAIR_PASS)
                         ? PprSelResult::success
                         : PprSelResult::fail);
    }

    const auto now = std::chrono::steady_clock::now();
    for (size_t i = 0; i < toSend.size(); ++i)
    {
        RtPprEntry& e = entries[sentIndex[i]];
        e.repairResult = toSend[i].repairResult;
        // Remember only a repair the CPU received and processed, so a send
        // that failed or a poll that timed out can be retried at once.
        if (sent && (e.repairResult !=
                     static_cast<uint16_t>(PPR_STATUS_REPAIR_NOT_PROCESSED)))
        {
            m_recentRepairs[RtPprKey{e.socNum, e.payload[0], e.payload[1],
                                     e.payload[2], e.payload[3]}] = now;
        }
    }
    writeStatusFile(rtpprPath, entries);

    lg2::info("[RtPPR] END processFile: {FILE}",
              "FILE", rtpprPath.filename().string());
}

size_t RtPprManager::markSkippedEntries(std::vector<RtPprEntry>& entries)
{
    using clock = std::chrono::steady_clock;
    const auto now    = clock::now();
    const auto window = std::chrono::seconds(m_duplicateSuppressSec);

    std::erase_if(m_recentRepairs, [&](const auto& item) {
        return now - item.second > window;
    });

    std::vector<RtPprKey> inFile;
    size_t skipped = 0;

    for (auto& e : entries)
    {
        const RtPprKey key{e.socNum, e.payload[0], e.payload[1],
                           e.payload[2], e.payload[3]};

        if (((e.payload[1] >> 15) & 0x1U) == 0)
        {
            e.skipReason = "SKIPPED_INVALID";
        }
        else if (m_recentRepairs.contains(key) ||
                 std::find(inFile.begin(), inFile.end(), key) != inFile.end())
        {
            e.skipReason = "SKIPPED_DUPLICATE";
        }

        if (!e.skipReason.empty())
        {
            lg2::warning("[RtPPR] Entry[{E}] soc={S} not sent: {WHY}",
                         "E", e.repairEntryNum, "S", e.socNum, "WHY",
                         e.skipReason);
            ++skipped;
            continue;
        }
        inFile.push_back(key);
    }

    return skipped;
}

bool RtPprManager::parseRtPprJson(const fs::path& path,
                                   std::vector<RtPprEntry>& entries)
{
    std::ifstream f(path);
    if (!f.is_open())
    {
        lg2::error("RtPprManager: cannot open {FILE}", "FILE", path.string());
        return false;
    }

    json j;
    try { j = json::parse(f); }
    catch (const json::exception& e)
    {
        lg2::error("RtPprManager: JSON parse error in {FILE}: {MSG}",
                   "FILE", path.string(), "MSG", e.what());
        return false;
    }

    if (!j.contains("pprDataIn") || !j["pprDataIn"].is_array())
    {
        lg2::error("RtPprManager: no 'pprDataIn' array in {FILE}",
                   "FILE", path.string());
        return false;
    }

    for (const auto& item : j["pprDataIn"])
    {
        RtPprEntry e;
        e.repairEntryNum = item.value("RepairEntryNum", 0u);
        e.repairType     = item.value("RepairType",     0u);
        e.socNum         = item.value("SocNum",         0u);
        e.fruText        = item.value("FruText",        std::string{});

        if (!item.contains("Payload") || !item["Payload"].is_array())
        {
            lg2::error("RtPprManager: entry missing Payload in {FILE} â€” skipping",
                       "FILE", path.string());
            continue;
        }
        const auto& pl = item["Payload"];
        for (int i = 0; i < PAYLOAD_SIZE && i < static_cast<int>(pl.size()); ++i)
            e.payload[i] = static_cast<uint16_t>(pl[i].get<uint32_t>());

        entries.push_back(e);
    }

    lg2::info("RtPprManager: parsed {N} PPR entries from {FILE}",
              "N", entries.size(), "FILE", path.filename().string());
    return !entries.empty();
}

bool RtPprManager::sendRepairData(std::vector<RtPprEntry>& entries)
{
    const size_t totalEntries = entries.size();

    lg2::info("[RtPPR] sendRepairData: {N} entries", "N", totalEntries);

    for (size_t ei = 0; ei < totalEntries; ++ei)
    {
        RtPprEntry& entry  = entries[ei];
        bool        isLast = (ei == totalEntries - 1);

        lg2::info("[RtPPR] Entry[{EI}] soc={S} repairType={T} "
                  "payload=[{P0},{P1},{P2},{P3},{P4},{P5},{P6},{P7},{P8},{P9}]",
                  "EI", ei, "S", entry.socNum, "T", entry.repairType,
                  "P0", entry.payload[0], "P1", entry.payload[1],
                  "P2", entry.payload[2], "P3", entry.payload[3],
                  "P4", entry.payload[4], "P5", entry.payload[5],
                  "P6", entry.payload[6], "P7", entry.payload[7],
                  "P8", entry.payload[8], "P9", entry.payload[9]);

        for (int offset = 0; offset < PAYLOAD_SIZE; ++offset)
        {
            struct set_ras_action_data_in Data{};
            Data.payload.repair_entry_num =
                static_cast<uint8_t>(entry.repairEntryNum);
            Data.payload.offset   = static_cast<uint8_t>(offset * 2);
            Data.payload.pay_load = entry.payload[offset];
            Data.ras_act_id       = RAS_ACTION_ID_RUNTIME_PPR;
            Data.eom_flag = (isLast && (offset == PAYLOAD_SIZE - 1)) ? 1 : 0;

            uint32_t     status  = 0;
            oob_status_t ret     = OOB_MAILBOX_ERR_END;
            int          retries = m_maxRetries;

            while (retries > 0)
            {
                ret = set_bmc_ras_action_status(
                    static_cast<uint8_t>(entry.socNum), Data, &status);
                if (ret == OOB_SUCCESS)
                {
                    lg2::info("[RtPPR] set_bmc_ras_action_status: soc={S} "
                              "entry={E} offset={O} status=0x{ST}",
                              "S", entry.socNum, "E", entry.repairEntryNum,
                              "O", offset, "ST", lg2::hex, status);
                    break;
                }
                --retries;
                lg2::warning("[RtPPR] set_bmc_ras_action_status failed: "
                             "soc={S} entry={E} offset={O} ret={R} left={RL}",
                             "S", entry.socNum, "E", entry.repairEntryNum,
                             "O", offset, "R", ret, "RL", retries);
                usleep(static_cast<useconds_t>(m_retryDelayUs));
            }

            if (ret != OOB_SUCCESS)
            {
                lg2::error("[RtPPR] set_bmc_ras_action_status exhausted retries: "
                           "soc={S} entry={E} offset={O}",
                           "S", entry.socNum, "E", entry.repairEntryNum,
                           "O", offset);
                return false;
            }
        }
    }

    lg2::info("[RtPPR] sendRepairData: all {N} entries sent", "N", totalEntries);
    return true;
}

bool RtPprManager::pollRepairStatus(std::vector<RtPprEntry>& entries)
{
    using clock = std::chrono::steady_clock;
    const auto deadline =
        clock::now() + std::chrono::milliseconds(m_statusPollTimeoutMs);

    for (auto& entry : entries)
    {
        struct get_ras_action_data_in Data{};
        Data.pay_load.repair_entry_num =
            static_cast<uint8_t>(entry.repairEntryNum);
        Data.ras_action_id = RAS_ACTION_ID_RUNTIME_PPR;

        bool done        = false;
        int  pollAttempt = 0;

        lg2::info("[RtPPR] pollRepairStatus: soc={S} entry={E} timeout={T}ms",
                  "S", entry.socNum, "E", entry.repairEntryNum,
                  "T", m_statusPollTimeoutMs);

        while (clock::now() < deadline)
        {
            struct ras_action_status status{};
            oob_status_t ret = get_bmc_ras_action_status(
                static_cast<uint8_t>(entry.socNum), Data, &status);
            ++pollAttempt;

            if (ret != OOB_SUCCESS)
            {
                lg2::warning("[RtPPR] get_bmc_ras_action_status failed: "
                             "soc={S} entry={E} ret={R} attempt={A}",
                             "S", entry.socNum, "E", entry.repairEntryNum,
                             "R", ret, "A", pollAttempt);
                usleep(static_cast<useconds_t>(m_retryDelayUs));
                continue;
            }

            lg2::info("[RtPPR] poll attempt={A}: soc={S} entry={E} "
                      "raw_result=0x{R}",
                      "A", pollAttempt, "S", entry.socNum,
                      "E", entry.repairEntryNum,
                      "R", lg2::hex,
                      static_cast<uint32_t>(status.repair_result));

            if (status.repair_result !=
                static_cast<uint16_t>(PPR_STATUS_REPAIR_NOT_PROCESSED))
            {
                entry.repairResult = status.repair_result;
                lg2::info("[RtPPR] result after {A} poll(s): soc={S} "
                          "entry={E} result=0x{R}",
                          "A", pollAttempt, "S", entry.socNum,
                          "E", entry.repairEntryNum,
                          "R", lg2::hex,
                          static_cast<uint32_t>(status.repair_result));
                done = true;
                break;
            }

            usleep(static_cast<useconds_t>(m_retryDelayUs));
        }

        if (!done)
        {
            lg2::error("[RtPPR] timed out waiting for PPR status: "
                       "soc={S} entry={E}",
                       "S", entry.socNum, "E", entry.repairEntryNum);
        }
    }

    return true;
}

void RtPprManager::logPprSel(const RtPprEntry& entry, PprSelResult result)
{
    DimmLocation dimm{};
    dimm.socket = static_cast<uint8_t>(entry.socNum & 0xF);
    if (auto loc = parseDimmLabel(entry.fruText))
    {
        dimm = *loc;
    }
    else
    {
        // The payload channel is the UMC channel, not the board DIMM
        // channel; report the location as unknown rather than a wrong DIMM.
        lg2::warning("[RtPPR] no DIMM label for soc={S} entry={E} "
                     "(FruText '{FRU}'), SEL location unknown",
                     "S", entry.socNum, "E", entry.repairEntryNum, "FRU",
                     entry.fruText);
    }

    // MemEvent: [5] socket, [6] channel, [7] slot, [8] 0xFF, [9] event type
    // PPR, [10] bits 3:2 time (run time), bits 1:0 result, [11..12] 0xFF
    const UnifiedSelData memEvent{
        memEventGeneralInfo, 0, 0, 0, 0, dimm.socket, dimm.channel,
        dimm.slot, unknownField, memEventTypePpr,
        static_cast<uint8_t>((pprTimeRuntime << 2) |
                             static_cast<uint8_t>(result)),
        unknownField, unknownField};

    // PPREvent "DIMM Info", laid out as the BIOS reports a soft PPR:
    // chip select, 0, bank, row (32-bit, big-endian)
    const uint8_t  chipSelect = (entry.payload[0] >> 13) & 0x3U;
    const uint8_t  bank       = (entry.payload[0] >> 3) & 0x1FU;
    const uint32_t row        = entry.payload[2] |
                                (static_cast<uint32_t>(entry.payload[3] & 0x3U)
                                 << 16);
    const UnifiedSelData pprEvent{
        pprEventGeneralInfo, 0, 0, 0, 0, pprEventSoftPpr, chipSelect, 0,
        bank, static_cast<uint8_t>(row >> 24), static_cast<uint8_t>(row >> 16),
        static_cast<uint8_t>(row >> 8), static_cast<uint8_t>(row)};

    // A SEL failure is logged and never affects the repair
    const bool memOk = addUnifiedSel(m_bus, memEvent);
    const bool pprOk = addUnifiedSel(m_bus, pprEvent);

    lg2::info("[RtPPR] SEL run time PPR {RESULT}: soc={S} entry={E} "
              "channel={CH} slot={SL} cs={CS} bank={B} row=0x{R} logged={OK}",
              "RESULT",
              result == PprSelResult::request
                  ? "request"
                  : (result == PprSelResult::success ? "success" : "fail"),
              "S", entry.socNum, "E", entry.repairEntryNum, "CH",
              static_cast<unsigned>(dimm.channel), "SL",
              static_cast<unsigned>(dimm.slot), "CS",
              static_cast<unsigned>(chipSelect), "B",
              static_cast<unsigned>(bank), "R",
              lg2::hex, row, "OK", memOk && pprOk);
}

void RtPprManager::writeStatusFile(const fs::path&              rtpprPath,
                                    const std::vector<RtPprEntry>& entries)
{
    const std::string origName  = rtpprPath.filename().string();
    const std::string statusName =
        origName.substr(0, origName.size() - 5) + "_status.json";
    const fs::path statusPath = rtpprPath.parent_path() / statusName;

    json j;
    j["pprStatusOut"] = json::array();

    for (const auto& e : entries)
    {
        json item;
        item["RepairEntryNum"]  = e.repairEntryNum;
        item["RepairType"]      = e.repairType;
        item["SocNum"]          = e.socNum;
        item["RepairResult"]    = e.repairResult;
        item["RepairResultStr"] =
            !e.skipReason.empty()                                 ? e.skipReason
            : (e.repairResult == PPR_STATUS_REPAIR_PASS)         ? "PASS"
            : (e.repairResult == PPR_STATUS_REPAIR_FAIL)          ? "FAIL"
            : (e.repairResult ==
               static_cast<uint16_t>(PPR_STATUS_REPAIR_NOT_PROCESSED)) ? "NOT_PROCESSED"
            : "UNKNOWN";
        j["pprStatusOut"].push_back(item);
    }

    std::ofstream f(statusPath);
    if (!f.is_open())
    {
        lg2::error("RtPprManager: cannot write status file {FILE}",
                   "FILE", statusPath.string());
        return;
    }
    f << j.dump(4) << '\n';
    lg2::info("RtPprManager: wrote status file {FILE}",
              "FILE", statusPath.string());
}

