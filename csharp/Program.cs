using System;
using Dss;

class Program
{
    static void Main()
    {
        Console.WriteLine("====================================================================");
        Console.WriteLine(" [C# Client] DSS Dynamic Shared Memory Verification & Example");
        Console.WriteLine("====================================================================");

        using var reg = new DdsTypeRegistry("./mock_xml");
        reg.Load();

        const string topic = "UMAA::MM::ObjectiveExecutorControl::ObjectiveExecutionStatusReportType";
        using var shmStore = new DssDomainShmStore(domainId: 0, shmSize: 10 * 1024 * 1024, reg);

        using var inst = reg.CreateInstance(topic);

        // 1. Basic & nested fields
        inst["timeStamp.seconds"]       = 1700009999L;
        inst["timeStamp.nanoseconds"]   = 123456;
        inst["state"]                   = "ACTIVE";
        inst["objectiveDetailedStatus"] = "MISSION_IN_PROGRESS";
        inst["warnings"]                = "LOW_BATTERY_WARNING";

        // 2. Fixed 16-byte NumericGUID fields via byte[]
        inst["source.id"]        = new byte[] { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06 };
        inst["source.parentID"]  = new byte[] { 0x99, 0x88, 0x77, 0x66 };
        inst["missionID"]        = new byte[] { 0xAA, 0xBB, 0xCC, 0xDD };
        inst["specializationID"] = new byte[] { 0x10, 0x20, 0x30, 0x40 };
        inst["taskID"]           = "{0x55, 0x66, 0x77}";

        // 3. Sequence of NumericGUID (childObjectiveIDs) via for-loop
        inst["childObjectiveIDs"].Clear();
        for (int i = 0; i < 3; i++)
        {
            inst["childObjectiveIDs"][i] = new byte[] { (byte)(0xD0 + i), 0x01, 0x02, 0x03 };
        }

        // 4. Upsert to Shared Memory (immediately visible to C++ and Python processes!)
        shmStore.Upsert(topic, inst);

        // 5. Lookup by @cond ("state" == "ACTIVE")
        var matches = shmStore.FindByCond(topic, topic, "state", "ACTIVE");
        Console.WriteLine($" * Matched ACTIVE records in SHM: {matches.Count}");
        foreach (var m in matches)
        {
            m.PrintAllValues();
            m.Dispose();
        }
    }
}
