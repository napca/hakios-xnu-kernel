# Xiaomi Poco F1 (beryllium)

This SDM845 package is for host development. The storage GUID is a placeholder. Do not boot or write using example geometry. Display and touch were observed on earlier private builds. Settings stalls on a CoreBluetooth barrier; UI, wireless and power management remain unqualified.

The five WCN3990 votes (L5, L7, L17, L25, L23) are 800, 1800, 1304, 3300 and 3300 mV. Verify regulator setpoints, command database and vote units before power testing. CE INTIDs are 446–457. OpenDuet now reserves 2 MiB for RMTFS at 0xf6301000 when missing on this board. Older boot images predate this change. The modeled memory audit does not establish ownership, firmware provenance or warm-stop retention on hardware.
