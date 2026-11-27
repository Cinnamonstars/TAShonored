// UpkDump: decompiles the UnrealScript classes in a UE3 package (.upk/.u) to
// .uc text files, one per class, so they can be searched with grep.
//
// Usage: UpkDump <package.upk> <output folder>
//
// The output is the game's own code, decompiled. Keep it out of this repo;
// only publish what we learn from it, not the dump itself.

using UELib;
using UELib.Core;

if (args.Length != 2)
{
    Console.Error.WriteLine("Usage: UpkDump <package.upk> <output folder>");
    return 1;
}

string outFolder = args[1];
string packagePath = Unpacker.EnsureUncompressed(args[0], Path.Combine(outFolder, "_unpacked"));
string outRoot = Path.Combine(outFolder, Path.GetFileNameWithoutExtension(packagePath));
Directory.CreateDirectory(outRoot);

var package = UnrealLoader.LoadPackage(packagePath, FileAccess.Read);
Console.WriteLine($"{Path.GetFileName(packagePath)}: version {package.Summary.Version}, " +
                  $"licensee {package.Summary.LicenseeVersion}, build {package.Build}");
package.InitializePackage();

int written = 0, failed = 0;
foreach (var obj in package.Objects)
{
    if ((int)obj <= 0 || obj is not UClass cls) continue;  // exports that are classes only
    string file = Path.Combine(outRoot, cls.Name + ".uc");
    try
    {
        File.WriteAllText(file, cls.Decompile());
        written++;
    }
    catch (Exception e)
    {
        File.WriteAllText(file, $"// Decompile failed: {e.GetType().Name}: {e.Message}\n");
        failed++;
    }
}
Console.WriteLine($"Wrote {written} classes to {outRoot} ({failed} failed)");
return 0;
