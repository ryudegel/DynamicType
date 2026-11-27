using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

namespace Dss
{
    public enum FieldKind
    {
        BOOLEAN = 0, BYTE = 1,
        INT16 = 2, UINT16 = 3, INT32 = 4, UINT32 = 5, INT64 = 6, UINT64 = 7,
        FLOAT32 = 8, FLOAT64 = 9, CHAR8 = 10, STRING = 11,
        ENUM = 12, TYPEDEF = 13, STRUCT = 14, UNION = 15, UNKNOWN = 16
    }

    internal static class NativeMethods
    {
        private const string DllName = "dss_core";

        public static byte[] ToUtf8NullTerminated(string s)
        {
            if (s == null) return new byte[] { 0 };
            int byteCount = Encoding.UTF8.GetByteCount(s);
            byte[] buf = new byte[byteCount + 1];
            Encoding.UTF8.GetBytes(s, 0, s.Length, buf, 0);
            buf[byteCount] = 0;
            return buf;
        }

        // 1. Registry
        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr dss_registry_create(byte[] rootOrFilePath, int useBinaryCache);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dss_registry_destroy(IntPtr reg);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dss_registry_set_cache_mode(IntPtr reg, int mode);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dss_registry_set_cache_path(IntPtr reg, byte[] cacheFilePath);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern UIntPtr dss_registry_load(IntPtr reg);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern UIntPtr dss_registry_load_from_path(IntPtr reg, byte[] targetPath);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dss_registry_load_file(IntPtr reg, byte[] filePath);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dss_registry_load_xml_string(IntPtr reg, byte[] xmlContent);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dss_registry_load_idl_string(IntPtr reg, byte[] idlContent, byte[] baseDir);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern UIntPtr dss_registry_get_type_count(IntPtr reg);

        // 2. DynamicInstance
        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr dss_instance_create(IntPtr reg, byte[] fqTypeName);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr dss_instance_clone(IntPtr inst);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dss_instance_destroy(IntPtr inst);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dss_instance_clear(IntPtr inst);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dss_instance_set_bool(IntPtr inst, byte[] path, int val);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dss_instance_set_int64(IntPtr inst, byte[] path, long val);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dss_instance_set_uint64(IntPtr inst, byte[] path, ulong val);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dss_instance_set_double(IntPtr inst, byte[] path, double val);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dss_instance_set_string(IntPtr inst, byte[] path, byte[] val);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dss_instance_set_bytes(IntPtr inst, byte[] path, byte[] data, UIntPtr len);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dss_instance_get_bool(IntPtr inst, byte[] path);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern long dss_instance_get_int64(IntPtr inst, byte[] path);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern ulong dss_instance_get_uint64(IntPtr inst, byte[] path);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern double dss_instance_get_double(IntPtr inst, byte[] path);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern UIntPtr dss_instance_get_string(IntPtr inst, byte[] path, byte[] outBuf, UIntPtr bufCap);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern UIntPtr dss_instance_get_bytes(IntPtr inst, byte[] path, byte[] outBuf, UIntPtr bufCap);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern UIntPtr dss_instance_get_element_count(IntPtr inst, byte[] path);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dss_instance_clear_sequence(IntPtr inst, byte[] path);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dss_instance_resize_sequence(IntPtr inst, byte[] path, UIntPtr count);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dss_instance_is_optional_present(IntPtr inst, byte[] fieldName);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dss_instance_reset_optional(IntPtr inst, byte[] fieldName);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern UIntPtr dss_instance_dump_values(IntPtr inst, byte[] outBuf, UIntPtr bufCap);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern UIntPtr dss_instance_calculate_cdr_size(IntPtr inst);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern UIntPtr dss_instance_to_cdr(IntPtr inst, byte[] outBuf, UIntPtr bufCap);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dss_instance_from_cdr(IntPtr inst, byte[] data, UIntPtr len);

        // 3. Shared Memory Store
        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr dss_store_create(int domainId, UIntPtr shmSize, IntPtr reg);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dss_store_destroy(IntPtr store);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dss_store_remove_segment(int domainId);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern UIntPtr dss_store_upsert(IntPtr store, byte[] topicName, IntPtr inst, byte[] outCdrBuf, UIntPtr cdrBufCap);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr dss_store_find_by_key(IntPtr store, byte[] topicName, IntPtr keyProbe);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern UIntPtr dss_store_find_by_cond_str(IntPtr store, byte[] topicName, byte[] fqTypeName, byte[] condField, byte[] targetVal, IntPtr[] outHandles, UIntPtr maxHandles);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern UIntPtr dss_store_find_by_cond_int(IntPtr store, byte[] topicName, byte[] fqTypeName, byte[] condField, long targetVal, IntPtr[] outHandles, UIntPtr maxHandles);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern UIntPtr dss_store_get_all(IntPtr store, byte[] topicName, byte[] fqTypeName, IntPtr[] outHandles, UIntPtr maxHandles);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern UIntPtr dss_store_count(IntPtr store, byte[] topicName);
    }

    /// <summary>
    /// Value wrapper supporting C++-style no-cast assignment & reading:
    /// inst["missionID"] = new byte[] { 1, 2, 3 };
    /// inst["childObjectiveIDs"][i] = guidBytes;
    /// inst["route"][i]["latitude"] = 35.5;
    /// </summary>
    public readonly struct DssValue
    {
        private readonly DynamicInstance _owner;
        private readonly string _path;
        private readonly object _raw;

        internal DssValue(DynamicInstance owner, string path)
        {
            _owner = owner;
            _path = path;
            _raw = null;
        }

        private DssValue(object raw)
        {
            _owner = null;
            _path = null;
            _raw = raw;
        }

        public DssValue this[int index]
        {
            get => new DssValue(_owner, $"{_path}[{index}]");
            set => _owner.SetObject($"{_path}[{index}]", value._raw ?? value);
        }

        public DssValue this[string subField]
        {
            get => new DssValue(_owner, subField.StartsWith("[") ? $"{_path}{subField}" : $"{_path}.{subField}");
            set => _owner.SetObject(subField.StartsWith("[") ? $"{_path}{subField}" : $"{_path}.{subField}", value._raw ?? value);
        }

        public int Size => _owner != null ? _owner.GetElementCount(_path) : 0;
        public void Clear() => _owner?.ClearSequence(_path);
        public bool Resize(int count) => _owner != null && _owner.ResizeSequence(_path, count);

        public byte[] ToBytes() => _owner != null ? _owner.GetBytes(_path) : (_raw as byte[] ?? Array.Empty<byte>());
        public override string ToString() => _owner != null ? _owner.GetString(_path) : (_raw?.ToString() ?? "");

        // Implicit conversions FROM user values (for assignment: inst["x"] = val)
        public static implicit operator DssValue(long v) => new DssValue(v);
        public static implicit operator DssValue(int v) => new DssValue((long)v);
        public static implicit operator DssValue(short v) => new DssValue((long)v);
        public static implicit operator DssValue(byte v) => new DssValue((long)v);
        public static implicit operator DssValue(ulong v) => new DssValue(v);
        public static implicit operator DssValue(uint v) => new DssValue((ulong)v);
        public static implicit operator DssValue(double v) => new DssValue(v);
        public static implicit operator DssValue(float v) => new DssValue((double)v);
        public static implicit operator DssValue(bool v) => new DssValue(v);
        public static implicit operator DssValue(string v) => new DssValue(v);
        public static implicit operator DssValue(byte[] v) => new DssValue(v);

        // Implicit conversions TO C# native types (for reading: long x = inst["x"])
        public static implicit operator long(DssValue v) => v._owner != null ? v._owner.GetInt64(v._path) : Convert.ToInt64(v._raw);
        public static implicit operator int(DssValue v) => (int)(long)v;
        public static implicit operator byte(DssValue v) => (byte)(long)v;
        public static implicit operator double(DssValue v) => v._owner != null ? v._owner.GetDouble(v._path) : Convert.ToDouble(v._raw);
        public static implicit operator bool(DssValue v) => v._owner != null ? v._owner.GetBool(v._path) : Convert.ToBoolean(v._raw);
        public static implicit operator string(DssValue v) => v.ToString();
        public static implicit operator byte[](DssValue v) => v.ToBytes();

        internal object RawValue => _raw;
        internal DynamicInstance Owner => _owner;
        internal string Path => _path;
    }

    public sealed class DynamicInstance : IDisposable
    {
        internal IntPtr Handle { get; private set; }

        internal DynamicInstance(IntPtr handle)
        {
            Handle = handle;
        }

        public static DynamicInstance Create(DdsTypeRegistry registry, string fqTypeName)
        {
            IntPtr h = NativeMethods.dss_instance_create(
                registry.Handle,
                NativeMethods.ToUtf8NullTerminated(fqTypeName));
            if (h == IntPtr.Zero)
                throw new InvalidOperationException($"Failed to create DynamicInstance for '{fqTypeName}'");
            return new DynamicInstance(h);
        }

        public DssValue this[string path]
        {
            get => new DssValue(this, path);
            set => SetObject(path, value.Owner != null ? (object)value.ToBytes() : value.RawValue);
        }

        internal bool SetObject(string path, object val)
        {
            if (val == null) return false;
            switch (val)
            {
                case bool b: return Set(path, b);
                case long l: return Set(path, l);
                case int i: return Set(path, (long)i);
                case short s: return Set(path, (long)s);
                case byte by: return Set(path, (long)by);
                case ulong ul: return Set(path, ul);
                case uint ui: return Set(path, (ulong)ui);
                case double d: return Set(path, d);
                case float f: return Set(path, (double)f);
                case string str: return Set(path, str);
                case byte[] bytes: return Set(path, bytes);
                default: return Set(path, val.ToString());
            }
        }

        public bool Set(string path, bool val) =>
            NativeMethods.dss_instance_set_bool(Handle, NativeMethods.ToUtf8NullTerminated(path), val ? 1 : 0) != 0;

        public bool Set(string path, long val) =>
            NativeMethods.dss_instance_set_int64(Handle, NativeMethods.ToUtf8NullTerminated(path), val) != 0;

        public bool Set(string path, ulong val) =>
            NativeMethods.dss_instance_set_uint64(Handle, NativeMethods.ToUtf8NullTerminated(path), val) != 0;

        public bool Set(string path, double val) =>
            NativeMethods.dss_instance_set_double(Handle, NativeMethods.ToUtf8NullTerminated(path), val) != 0;

        public bool Set(string path, string val) =>
            NativeMethods.dss_instance_set_string(Handle, NativeMethods.ToUtf8NullTerminated(path), NativeMethods.ToUtf8NullTerminated(val)) != 0;

        public bool Set(string path, byte[] data) =>
            NativeMethods.dss_instance_set_bytes(Handle, NativeMethods.ToUtf8NullTerminated(path), data, (UIntPtr)(data?.Length ?? 0)) != 0;

        public bool GetBool(string path) =>
            NativeMethods.dss_instance_get_bool(Handle, NativeMethods.ToUtf8NullTerminated(path)) != 0;

        public long GetInt64(string path) =>
            NativeMethods.dss_instance_get_int64(Handle, NativeMethods.ToUtf8NullTerminated(path));

        public double GetDouble(string path) =>
            NativeMethods.dss_instance_get_double(Handle, NativeMethods.ToUtf8NullTerminated(path));

        public string GetString(string path)
        {
            byte[] p = NativeMethods.ToUtf8NullTerminated(path);
            ulong len = (ulong)NativeMethods.dss_instance_get_string(Handle, p, null, UIntPtr.Zero);
            if (len == 0) return string.Empty;
            byte[] buf = new byte[len + 1];
            NativeMethods.dss_instance_get_string(Handle, p, buf, (UIntPtr)(len + 1));
            return Encoding.UTF8.GetString(buf, 0, (int)len);
        }

        public byte[] GetBytes(string path)
        {
            byte[] p = NativeMethods.ToUtf8NullTerminated(path);
            ulong len = (ulong)NativeMethods.dss_instance_get_bytes(Handle, p, null, UIntPtr.Zero);
            if (len == 0) return Array.Empty<byte>();
            byte[] buf = new byte[len];
            NativeMethods.dss_instance_get_bytes(Handle, p, buf, (UIntPtr)len);
            return buf;
        }

        public int GetElementCount(string path) =>
            (int)(ulong)NativeMethods.dss_instance_get_element_count(Handle, NativeMethods.ToUtf8NullTerminated(path));

        public void Clear() => NativeMethods.dss_instance_clear(Handle);

        public void Reset() => Clear();

        public void ClearSequence(string path) =>
            NativeMethods.dss_instance_clear_sequence(Handle, NativeMethods.ToUtf8NullTerminated(path));

        public bool ResizeSequence(string path, int count) =>
            NativeMethods.dss_instance_resize_sequence(Handle, NativeMethods.ToUtf8NullTerminated(path), (UIntPtr)count) != 0;

        public bool IsOptionalPresent(string fieldName) =>
            NativeMethods.dss_instance_is_optional_present(Handle, NativeMethods.ToUtf8NullTerminated(fieldName)) != 0;

        public void ResetOptional(string fieldName) =>
            NativeMethods.dss_instance_reset_optional(Handle, NativeMethods.ToUtf8NullTerminated(fieldName));

        public int CalculateCdrSize() =>
            (int)(ulong)NativeMethods.dss_instance_calculate_cdr_size(Handle);

        public byte[] ToCdrBuffer()
        {
            ulong sz = (ulong)NativeMethods.dss_instance_to_cdr(Handle, null, UIntPtr.Zero);
            if (sz == 0) return Array.Empty<byte>();
            byte[] buf = new byte[sz];
            NativeMethods.dss_instance_to_cdr(Handle, buf, (UIntPtr)sz);
            return buf;
        }

        public bool FromCdrBuffer(byte[] cdr) =>
            cdr != null && NativeMethods.dss_instance_from_cdr(Handle, cdr, (UIntPtr)cdr.Length) != 0;

        public string DumpValues()
        {
            ulong sz = (ulong)NativeMethods.dss_instance_dump_values(Handle, null, UIntPtr.Zero);
            if (sz == 0) return string.Empty;
            byte[] buf = new byte[sz + 1];
            NativeMethods.dss_instance_dump_values(Handle, buf, (UIntPtr)(sz + 1));
            return Encoding.UTF8.GetString(buf, 0, (int)sz);
        }

        public void PrintAllValues() => Console.Write(DumpValues());

        public void Dispose()
        {
            if (Handle != IntPtr.Zero)
            {
                NativeMethods.dss_instance_destroy(Handle);
                Handle = IntPtr.Zero;
            }
            GC.SuppressFinalize(this);
        }

        ~DynamicInstance() => Dispose();
    }

    public enum CacheValidationMode
    {
        Disabled = 0,
        Fingerprint = 1,
        TrustCache = 2
    }

    public sealed class DdsTypeRegistry : IDisposable
    {
        internal IntPtr Handle { get; private set; }

        public DdsTypeRegistry(string rootOrFilePath = ".", bool useBinaryCache = true)
        {
            Handle = NativeMethods.dss_registry_create(
                NativeMethods.ToUtf8NullTerminated(rootOrFilePath),
                useBinaryCache ? 1 : 0);
        }

        public DdsTypeRegistry(string rootOrFilePath, CacheValidationMode cacheMode, string? cacheFilePath = null)
        {
            Handle = NativeMethods.dss_registry_create(
                NativeMethods.ToUtf8NullTerminated(rootOrFilePath),
                (int)cacheMode);
            if (!string.IsNullOrEmpty(cacheFilePath))
            {
                SetCachePath(cacheFilePath);
            }
        }

        public void SetCacheMode(CacheValidationMode mode) =>
            NativeMethods.dss_registry_set_cache_mode(Handle, (int)mode);

        public void SetCachePath(string? cacheFilePath) =>
            NativeMethods.dss_registry_set_cache_path(Handle, NativeMethods.ToUtf8NullTerminated(cacheFilePath ?? ""));

        public int Load() => (int)(ulong)NativeMethods.dss_registry_load(Handle);

        public int LoadFromPath(string path) =>
            (int)(ulong)NativeMethods.dss_registry_load_from_path(Handle, NativeMethods.ToUtf8NullTerminated(path));

        public bool LoadXmlString(string xml) =>
            NativeMethods.dss_registry_load_xml_string(Handle, NativeMethods.ToUtf8NullTerminated(xml)) != 0;

        public bool LoadIdlString(string idl, string baseDir = ".") =>
            NativeMethods.dss_registry_load_idl_string(
                Handle,
                NativeMethods.ToUtf8NullTerminated(idl),
                NativeMethods.ToUtf8NullTerminated(baseDir)) != 0;

        public DynamicInstance CreateInstance(string fqTypeName) => DynamicInstance.Create(this, fqTypeName);

        public void Dispose()
        {
            if (Handle != IntPtr.Zero)
            {
                NativeMethods.dss_registry_destroy(Handle);
                Handle = IntPtr.Zero;
            }
            GC.SuppressFinalize(this);
        }

        ~DdsTypeRegistry() => Dispose();
    }

    public sealed class DssDomainShmStore : IDisposable
    {
        internal IntPtr Handle { get; private set; }

        public DssDomainShmStore(int domainId, long shmSize, DdsTypeRegistry registry)
        {
            Handle = NativeMethods.dss_store_create(domainId, (UIntPtr)shmSize, registry.Handle);
            if (Handle == IntPtr.Zero)
                throw new InvalidOperationException($"Failed to open/create shared memory for domain {domainId}");
        }

        public static void RemoveSegment(int domainId) => NativeMethods.dss_store_remove_segment(domainId);

        public byte[] Upsert(string topicName, DynamicInstance inst)
        {
            int cap = inst.CalculateCdrSize();
            byte[] cdr = cap > 0 ? new byte[cap] : null;
            ulong written = (ulong)NativeMethods.dss_store_upsert(
                Handle,
                NativeMethods.ToUtf8NullTerminated(topicName),
                inst.Handle,
                cdr,
                (UIntPtr)cap);
            return written > 0 ? cdr : Array.Empty<byte>();
        }

        public DynamicInstance FindByKey(string topicName, DynamicInstance keyProbe)
        {
            IntPtr h = NativeMethods.dss_store_find_by_key(
                Handle,
                NativeMethods.ToUtf8NullTerminated(topicName),
                keyProbe.Handle);
            return h != IntPtr.Zero ? new DynamicInstance(h) : null;
        }

        public List<DynamicInstance> FindByCond(string topicName, string fqTypeName, string condField, string targetValue)
        {
            byte[] bTopic = NativeMethods.ToUtf8NullTerminated(topicName);
            byte[] bType = NativeMethods.ToUtf8NullTerminated(fqTypeName);
            byte[] bField = NativeMethods.ToUtf8NullTerminated(condField);
            byte[] bVal = NativeMethods.ToUtf8NullTerminated(targetValue);

            ulong cnt = (ulong)NativeMethods.dss_store_find_by_cond_str(Handle, bTopic, bType, bField, bVal, null, UIntPtr.Zero);
            var list = new List<DynamicInstance>((int)cnt);
            if (cnt == 0) return list;

            IntPtr[] handles = new IntPtr[cnt];
            NativeMethods.dss_store_find_by_cond_str(Handle, bTopic, bType, bField, bVal, handles, (UIntPtr)cnt);
            foreach (IntPtr h in handles)
            {
                if (h != IntPtr.Zero) list.Add(new DynamicInstance(h));
            }
            return list;
        }

        public List<DynamicInstance> FindByCond(string topicName, string fqTypeName, string condField, long targetValue)
        {
            byte[] bTopic = NativeMethods.ToUtf8NullTerminated(topicName);
            byte[] bType = NativeMethods.ToUtf8NullTerminated(fqTypeName);
            byte[] bField = NativeMethods.ToUtf8NullTerminated(condField);

            ulong cnt = (ulong)NativeMethods.dss_store_find_by_cond_int(Handle, bTopic, bType, bField, targetValue, null, UIntPtr.Zero);
            var list = new List<DynamicInstance>((int)cnt);
            if (cnt == 0) return list;

            IntPtr[] handles = new IntPtr[cnt];
            NativeMethods.dss_store_find_by_cond_int(Handle, bTopic, bType, bField, targetValue, handles, (UIntPtr)cnt);
            foreach (IntPtr h in handles)
            {
                if (h != IntPtr.Zero) list.Add(new DynamicInstance(h));
            }
            return list;
        }

        public int Count(string topicName) =>
            (int)(ulong)NativeMethods.dss_store_count(Handle, NativeMethods.ToUtf8NullTerminated(topicName));

        public void Dispose()
        {
            if (Handle != IntPtr.Zero)
            {
                NativeMethods.dss_store_destroy(Handle);
                Handle = IntPtr.Zero;
            }
            GC.SuppressFinalize(this);
        }

        ~DssDomainShmStore() => Dispose();
    }
}
