// Feeds "timestamp,key,evictionTime,size" lines to the authors' unmodified OlkenPlusPlus class.
using TTLsMatter.Datasets.Common.Entities;
using TTLsMatter.MRC.OlkenPlusPlus;
var path = args[0]; long maxCache = long.Parse(args[1]); uint block = uint.Parse(args[2]);
var algo = new OlkenPlusPlus(maxCache, block, block, false);
foreach (var line in File.ReadLines(path)) {
    var p = line.Split(',');
    algo.AddRequest(new Request { Timestamp = uint.Parse(p[0]), KeyHash = ulong.Parse(p[1]), EvictionTime = uint.Parse(p[2]), KeySize = 0, ValueSize = uint.Parse(p[3]) });
}
Console.Write(algo.GetMrc_FixedBlockSize());
