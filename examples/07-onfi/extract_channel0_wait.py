# Channel-0-specific transaction waiting time.
#
# The simulator's own device-wide Average_Write/Read_Transaction_Waiting_Time
# fields average over ALL 16 channels' queues -- 15 of which are completely
# idle in this diagnostic's own single-channel workload (Channel_IDs=0 only),
# which dilutes any real contention on channel 0 down to near-zero. Each
# per-queue element (SSDDevice.TSU.User_Read/Write_TR_Queue.Priority.*) does
# carry its own channel/chip/priority identity, but only in its own `Name`
# attribute (e.g. "User_Read_TR_Queue@0@1@HIGH" = channel 0, chip 1, HIGH
# priority) -- not in the XML tag itself, which repeats once per instance.
# This walks every such element, keeps only the ones whose Name starts with
# channel 0 (both LUNs/chips, both read and write, every priority), and
# reports the dequeued-transaction-count-weighted average of their own
# Avg_Transaction_Waiting_Time -- the channel-0-specific contention signal
# the README's own prose investigation found by hand, now reproducible
# directly from a result document.
#
# Usage: python3 extract_channel0_wait.py <workload_scenario_1.xml>
# Prints: <weighted_avg_waiting_time_ns>,<total_transactions_counted>
import sys
import xml.etree.ElementTree as ET

xml_path = sys.argv[1]
root = ET.parse(xml_path).getroot()

total_weighted = 0.0
total_count = 0

for el in root.iter():
    name = el.attrib.get('Name', '')
    if not name.startswith(('User_Read_TR_Queue@0@', 'User_Write_TR_Queue@0@')):
        continue
    dequeued = int(el.attrib.get('No_Of_Transactions_Dequeued', '0'))
    wait = float(el.attrib.get('Avg_Transaction_Waiting_Time', '0'))
    if dequeued > 0:
        total_weighted += wait * dequeued
        total_count += dequeued

avg = total_weighted / total_count if total_count > 0 else 0.0
print(f"{avg:.6f},{total_count}")
