"""
dss_client.py - Python Wrapper for DSS Dynamic Type & Shared Memory Library (libdss_core.so / dss_core.dll)
Provides identical syntax to C++ DynamicInstance, DdsTypeRegistry, DssDomainShmStore, and DssUdpNode.
"""

import ctypes
import os
import platform
from typing import Any, List, Optional, Sequence, Union


class FieldKind:
    BOOLEAN = 0
    BYTE = 1
    INT16 = 2
    UINT16 = 3
    INT32 = 4
    UINT32 = 5
    INT64 = 6
    UINT64 = 7
    FLOAT32 = 8
    FLOAT64 = 9
    CHAR8 = 10
    STRING = 11
    ENUM = 12
    TYPEDEF = 13
    STRUCT = 14
    UNION = 15
    UNKNOWN = 16


def _load_dss_library(lib_path: Optional[str] = None) -> ctypes.CDLL:
    if lib_path and os.path.exists(lib_path):
        lib = ctypes.CDLL(lib_path)
    else:
        here = os.path.dirname(os.path.abspath(__file__))
        parent = os.path.dirname(here)
        is_win = platform.system() == "Windows"
        candidates = (
            ["dss_core.dll", os.path.join(here, "dss_core.dll"), os.path.join(parent, "dss_core.dll"),
             os.path.join(parent, "Release", "dss_core.dll"), os.path.join(parent, "x64", "Release", "dss_core.dll")]
            if is_win
            else ["libdss_core.so", os.path.join(here, "libdss_core.so"), os.path.join(parent, "libdss_core.so")]
        )
        lib = None
        for cand in candidates:
            if os.path.exists(cand):
                lib = ctypes.CDLL(cand)
                break
        if lib is None:
            lib = ctypes.CDLL(candidates[0])

    c_void_p = ctypes.c_void_p
    c_char_p = ctypes.c_char_p
    c_int = ctypes.c_int
    c_int64 = ctypes.c_int64
    c_uint64 = ctypes.c_uint64
    c_uint16 = ctypes.c_uint16
    c_double = ctypes.c_double
    c_size_t = ctypes.c_size_t
    c_uint8_p = ctypes.POINTER(ctypes.c_uint8)
    c_void_pp = ctypes.POINTER(ctypes.c_void_p)

    # 1. Registry
    lib.dss_registry_create.argtypes = [c_char_p, c_int]
    lib.dss_registry_create.restype = c_void_p
    lib.dss_registry_destroy.argtypes = [c_void_p]
    lib.dss_registry_destroy.restype = None
    lib.dss_registry_set_cache_mode.argtypes = [c_void_p, c_int]
    lib.dss_registry_set_cache_mode.restype = None
    lib.dss_registry_set_cache_path.argtypes = [c_void_p, c_char_p]
    lib.dss_registry_set_cache_path.restype = None
    lib.dss_registry_load.argtypes = [c_void_p]
    lib.dss_registry_load.restype = c_size_t
    lib.dss_registry_load_from_path.argtypes = [c_void_p, c_char_p]
    lib.dss_registry_load_from_path.restype = c_size_t
    lib.dss_registry_load_file.argtypes = [c_void_p, c_char_p]
    lib.dss_registry_load_file.restype = c_int
    lib.dss_registry_load_xml_string.argtypes = [c_void_p, c_char_p]
    lib.dss_registry_load_xml_string.restype = c_int
    lib.dss_registry_load_idl_string.argtypes = [c_void_p, c_char_p, c_char_p]
    lib.dss_registry_load_idl_string.restype = c_int
    lib.dss_registry_get_type_count.argtypes = [c_void_p]
    lib.dss_registry_get_type_count.restype = c_size_t
    lib.dss_registry_has_type.argtypes = [c_void_p, c_char_p]
    lib.dss_registry_has_type.restype = c_int

    # 2. Instance
    lib.dss_instance_create.argtypes = [c_void_p, c_char_p]
    lib.dss_instance_create.restype = c_void_p
    lib.dss_instance_clone.argtypes = [c_void_p]
    lib.dss_instance_clone.restype = c_void_p
    lib.dss_instance_destroy.argtypes = [c_void_p]
    lib.dss_instance_destroy.restype = None
    lib.dss_instance_clear.argtypes = [c_void_p]
    lib.dss_instance_clear.restype = None

    lib.dss_instance_set_bool.argtypes = [c_void_p, c_char_p, c_int]
    lib.dss_instance_set_bool.restype = c_int
    lib.dss_instance_set_int64.argtypes = [c_void_p, c_char_p, c_int64]
    lib.dss_instance_set_int64.restype = c_int
    lib.dss_instance_set_uint64.argtypes = [c_void_p, c_char_p, c_uint64]
    lib.dss_instance_set_uint64.restype = c_int
    lib.dss_instance_set_double.argtypes = [c_void_p, c_char_p, c_double]
    lib.dss_instance_set_double.restype = c_int
    lib.dss_instance_set_string.argtypes = [c_void_p, c_char_p, c_char_p]
    lib.dss_instance_set_string.restype = c_int
    lib.dss_instance_set_bytes.argtypes = [c_void_p, c_char_p, c_uint8_p, c_size_t]
    lib.dss_instance_set_bytes.restype = c_int

    lib.dss_instance_get_bool.argtypes = [c_void_p, c_char_p]
    lib.dss_instance_get_bool.restype = c_int
    lib.dss_instance_get_int64.argtypes = [c_void_p, c_char_p]
    lib.dss_instance_get_int64.restype = c_int64
    lib.dss_instance_get_uint64.argtypes = [c_void_p, c_char_p]
    lib.dss_instance_get_uint64.restype = c_uint64
    lib.dss_instance_get_double.argtypes = [c_void_p, c_char_p]
    lib.dss_instance_get_double.restype = c_double
    lib.dss_instance_get_string.argtypes = [c_void_p, c_char_p, c_char_p, c_size_t]
    lib.dss_instance_get_string.restype = c_size_t
    lib.dss_instance_get_bytes.argtypes = [c_void_p, c_char_p, c_uint8_p, c_size_t]
    lib.dss_instance_get_bytes.restype = c_size_t

    lib.dss_instance_get_element_count.argtypes = [c_void_p, c_char_p]
    lib.dss_instance_get_element_count.restype = c_size_t
    lib.dss_instance_clear_sequence.argtypes = [c_void_p, c_char_p]
    lib.dss_instance_clear_sequence.restype = None
    lib.dss_instance_resize_sequence.argtypes = [c_void_p, c_char_p, c_size_t]
    lib.dss_instance_resize_sequence.restype = c_int

    lib.dss_instance_is_optional_present.argtypes = [c_void_p, c_char_p]
    lib.dss_instance_is_optional_present.restype = c_int
    lib.dss_instance_reset_optional.argtypes = [c_void_p, c_char_p]
    lib.dss_instance_reset_optional.restype = None

    lib.dss_instance_get_field_kind.argtypes = [c_void_p, c_char_p]
    lib.dss_instance_get_field_kind.restype = c_int
    lib.dss_instance_get_field_type_name.argtypes = [c_void_p, c_char_p, c_char_p, c_size_t]
    lib.dss_instance_get_field_type_name.restype = c_size_t
    lib.dss_instance_dump_values.argtypes = [c_void_p, c_char_p, c_size_t]
    lib.dss_instance_dump_values.restype = c_size_t
    lib.dss_instance_dump_field_names.argtypes = [c_void_p, c_int, c_char_p, c_size_t]
    lib.dss_instance_dump_field_names.restype = c_size_t
    lib.dss_instance_dump_field_info.argtypes = [c_void_p, c_char_p, c_char_p, c_size_t]
    lib.dss_instance_dump_field_info.restype = c_size_t

    lib.dss_instance_calculate_cdr_size.argtypes = [c_void_p]
    lib.dss_instance_calculate_cdr_size.restype = c_size_t
    lib.dss_instance_to_cdr.argtypes = [c_void_p, c_uint8_p, c_size_t]
    lib.dss_instance_to_cdr.restype = c_size_t
    lib.dss_instance_from_cdr.argtypes = [c_void_p, c_uint8_p, c_size_t]
    lib.dss_instance_from_cdr.restype = c_int
    lib.dss_instance_extract_key_bytes.argtypes = [c_void_p, c_uint8_p, c_size_t]
    lib.dss_instance_extract_key_bytes.restype = c_size_t

    # 3. Store
    lib.dss_store_create.argtypes = [c_int, c_size_t, c_void_p]
    lib.dss_store_create.restype = c_void_p
    lib.dss_store_destroy.argtypes = [c_void_p]
    lib.dss_store_destroy.restype = None
    lib.dss_store_remove_segment.argtypes = [c_int]
    lib.dss_store_remove_segment.restype = None
    lib.dss_store_upsert.argtypes = [c_void_p, c_char_p, c_void_p, c_uint8_p, c_size_t]
    lib.dss_store_upsert.restype = c_size_t
    lib.dss_store_find_by_key.argtypes = [c_void_p, c_char_p, c_void_p]
    lib.dss_store_find_by_key.restype = c_void_p
    lib.dss_store_find_by_cond_str.argtypes = [c_void_p, c_char_p, c_char_p, c_char_p, c_char_p, c_void_pp, c_size_t]
    lib.dss_store_find_by_cond_str.restype = c_size_t
    lib.dss_store_find_by_cond_int.argtypes = [c_void_p, c_char_p, c_char_p, c_char_p, c_int64, c_void_pp, c_size_t]
    lib.dss_store_find_by_cond_int.restype = c_size_t
    lib.dss_store_get_all.argtypes = [c_void_p, c_char_p, c_char_p, c_void_pp, c_size_t]
    lib.dss_store_get_all.restype = c_size_t
    lib.dss_store_count.argtypes = [c_void_p, c_char_p]
    lib.dss_store_count.restype = c_size_t
    lib.dss_store_free_shm_bytes.argtypes = [c_void_p]
    lib.dss_store_free_shm_bytes.restype = c_size_t

    # 4. UDP & Agent
    lib.dss_udp_create.argtypes = [c_uint16]
    lib.dss_udp_create.restype = c_void_p
    lib.dss_udp_destroy.argtypes = [c_void_p]
    lib.dss_udp_destroy.restype = None
    lib.dss_udp_port.argtypes = [c_void_p]
    lib.dss_udp_port.restype = c_uint16
    lib.dss_udp_send_notification.argtypes = [c_void_p, c_uint16, c_char_p, c_void_p, c_int]
    lib.dss_udp_send_notification.restype = c_int

    lib.dss_agent_create.argtypes = [c_uint16, c_void_p, c_void_p]
    lib.dss_agent_create.restype = c_void_p
    lib.dss_agent_destroy.argtypes = [c_void_p]
    lib.dss_agent_destroy.restype = None
    lib.dss_agent_process_once.argtypes = [c_void_p]
    lib.dss_agent_process_once.restype = c_int

    return lib


_LIB: Optional[ctypes.CDLL] = None


def get_lib(lib_path: Optional[str] = None) -> ctypes.CDLL:
    global _LIB
    if _LIB is None or lib_path is not None:
        _LIB = _load_dss_library(lib_path)
    return _LIB


class FieldProxy:
    """Chained field proxy supporting C++-style inst["a.b"][i][j] = val and direct comparisons."""

    def __init__(self, instance: "DynamicInstance", path: str):
        self._inst = instance
        self._path = path

    @property
    def path(self) -> str:
        return self._path

    def _sub_path(self, key: Union[int, str]) -> str:
        if isinstance(key, int):
            return f"{self._path}[{key}]"
        s = str(key)
        if s.startswith("["):
            return f"{self._path}{s}"
        return f"{self._path}.{s}"

    def __getitem__(self, key: Union[int, str]) -> "FieldProxy":
        return FieldProxy(self._inst, self._sub_path(key))

    def __setitem__(self, key: Union[int, str], val: Any) -> None:
        self._inst.set(self._sub_path(key), val)

    def size(self) -> int:
        return self._inst.get_element_count(self._path)

    def __len__(self) -> int:
        return self.size()

    def clear(self) -> None:
        self._inst.clear_sequence(self._path)

    def resize(self, count: int) -> bool:
        return self._inst.resize_sequence(self._path, count)

    def bytes(self) -> bytes:
        return self._inst.get_as_bytes(self._path)

    def to_list(self) -> List[int]:
        return list(self.bytes())

    def __bytes__(self) -> bytes:
        return self.bytes()

    def __int__(self) -> int:
        return self._inst.get_int(self._path)

    def __float__(self) -> float:
        return self._inst.get_float(self._path)

    def __bool__(self) -> bool:
        return bool(self._inst.get_int(self._path))

    def __str__(self) -> str:
        return self._inst.get_string(self._path)

    def __repr__(self) -> str:
        return f"FieldProxy({self._path!r}, value={str(self)!r})"

    def __eq__(self, other: Any) -> bool:
        if isinstance(other, FieldProxy):
            b1 = self.bytes()
            b2 = other.bytes()
            if b1 or b2:
                return b1 == b2
            return str(self) == str(other)
        if isinstance(other, str):
            cur = str(self)
            if cur == other:
                return True
            if "(" in cur and cur.split("(", 1)[0] == other:
                return True
            return False
        if isinstance(other, (bytes, bytearray, list, tuple)):
            cur_b = list(self.bytes())
            rhs_b = [int(x) & 0xFF for x in other]
            if len(cur_b) < len(rhs_b):
                return False
            if cur_b[: len(rhs_b)] != rhs_b:
                return False
            return all(x == 0 for x in cur_b[len(rhs_b) :])
        if isinstance(other, float):
            return abs(float(self) - other) < 1e-9
        if isinstance(other, int):
            return int(self) == other
        return False


class DynamicInstance:
    """Python wrapper for dss::DynamicInstance."""

    def __init__(self, handle: int, lib: Optional[ctypes.CDLL] = None):
        self._lib = lib or get_lib()
        self._handle = ctypes.c_void_p(handle)

    @classmethod
    def create(cls, registry: "DdsTypeRegistry", fq_type_name: str) -> "DynamicInstance":
        lib = registry._lib
        h = lib.dss_instance_create(registry._handle, fq_type_name.encode("utf-8"))
        if not h:
            raise RuntimeError(f"Failed to create DynamicInstance for '{fq_type_name}'")
        return cls(h, lib)

    def __del__(self):
        if getattr(self, "_handle", None) and self._handle.value:
            self._lib.dss_instance_destroy(self._handle)
            self._handle = ctypes.c_void_p(0)

    def __getitem__(self, path: str) -> FieldProxy:
        return FieldProxy(self, path)

    def __setitem__(self, path: str, val: Any) -> None:
        self.set(path, val)

    def set(self, path: str, val: Any) -> bool:
        if isinstance(val, FieldProxy):
            b = val.bytes()
            if b:
                return self.set(path, b)
            return self.set(path, str(val))

        b_path = path.encode("utf-8")
        if isinstance(val, bool):
            return bool(self._lib.dss_instance_set_bool(self._handle, b_path, 1 if val else 0))
        if isinstance(val, int):
            if val < 0:
                return bool(self._lib.dss_instance_set_int64(self._handle, b_path, val))
            if val > 0x7FFFFFFFFFFFFFFF:
                return bool(self._lib.dss_instance_set_uint64(self._handle, b_path, val))
            return bool(self._lib.dss_instance_set_int64(self._handle, b_path, val))
        if isinstance(val, float):
            return bool(self._lib.dss_instance_set_double(self._handle, b_path, val))
        if isinstance(val, str):
            return bool(self._lib.dss_instance_set_string(self._handle, b_path, val.encode("utf-8")))
        if isinstance(val, (bytes, bytearray, list, tuple)):
            raw = bytes(int(x) & 0xFF for x in val)
            n = len(raw)
            buf = (ctypes.c_uint8 * n).from_buffer_copy(raw) if n > 0 else None
            return bool(self._lib.dss_instance_set_bytes(self._handle, b_path, buf, n))
        return bool(self._lib.dss_instance_set_string(self._handle, b_path, str(val).encode("utf-8")))

    def get_int(self, path: str) -> int:
        return int(self._lib.dss_instance_get_int64(self._handle, path.encode("utf-8")))

    def get_float(self, path: str) -> float:
        return float(self._lib.dss_instance_get_double(self._handle, path.encode("utf-8")))

    def get_string(self, path: str) -> str:
        b_path = path.encode("utf-8")
        length = self._lib.dss_instance_get_string(self._handle, b_path, None, 0)
        if length == 0:
            return ""
        buf = ctypes.create_string_buffer(length + 1)
        self._lib.dss_instance_get_string(self._handle, b_path, buf, length + 1)
        return buf.value.decode("utf-8", errors="replace")

    def get_as_bytes(self, path: str) -> bytes:
        b_path = path.encode("utf-8")
        length = self._lib.dss_instance_get_bytes(self._handle, b_path, None, 0)
        if length == 0:
            return b""
        buf = (ctypes.c_uint8 * length)()
        self._lib.dss_instance_get_bytes(self._handle, b_path, buf, length)
        return bytes(buf)

    def get_element_count(self, path: str) -> int:
        return int(self._lib.dss_instance_get_element_count(self._handle, path.encode("utf-8")))

    def clear(self) -> None:
        self._lib.dss_instance_clear(self._handle)

    def reset(self) -> None:
        self.clear()

    def clear_sequence(self, path: str) -> None:
        self._lib.dss_instance_clear_sequence(self._handle, path.encode("utf-8"))

    def resize_sequence(self, path: str, count: int) -> bool:
        return bool(self._lib.dss_instance_resize_sequence(self._handle, path.encode("utf-8"), count))

    def is_optional_present(self, field_name: str) -> bool:
        return bool(self._lib.dss_instance_is_optional_present(self._handle, field_name.encode("utf-8")))

    def reset_optional(self, field_name: str) -> None:
        self._lib.dss_instance_reset_optional(self._handle, field_name.encode("utf-8"))

    def calculate_cdr_size(self) -> int:
        return int(self._lib.dss_instance_calculate_cdr_size(self._handle))

    def to_cdr_buffer(self) -> bytes:
        sz = self._lib.dss_instance_to_cdr(self._handle, None, 0)
        if sz == 0:
            return b""
        buf = (ctypes.c_uint8 * sz)()
        self._lib.dss_instance_to_cdr(self._handle, buf, sz)
        return bytes(buf)

    def from_cdr_buffer(self, cdr_bytes: Union[bytes, bytearray]) -> bool:
        raw = bytes(cdr_bytes)
        if not raw:
            return False
        buf = (ctypes.c_uint8 * len(raw)).from_buffer_copy(raw)
        return bool(self._lib.dss_instance_from_cdr(self._handle, buf, len(raw)))

    def dump_values(self) -> str:
        sz = self._lib.dss_instance_dump_values(self._handle, None, 0)
        if sz == 0:
            return ""
        buf = ctypes.create_string_buffer(sz + 1)
        self._lib.dss_instance_dump_values(self._handle, buf, sz + 1)
        return buf.value.decode("utf-8", errors="replace")

    def print_all_values(self) -> None:
        print(self.dump_values(), end="")


class DdsTypeRegistry:
    """Python wrapper for dss::DdsTypeRegistry."""

    CACHE_DISABLED = 0
    CACHE_FINGERPRINT = 1
    CACHE_TRUST = 2

    def __init__(
        self,
        root_or_file_path: str = ".",
        use_binary_cache: bool = True,
        lib_path: Optional[str] = None,
        cache_mode: Optional[int] = None,
        cache_path: Optional[str] = None,
    ):
        self._lib = get_lib(lib_path)
        if cache_mode is None:
            mode_val = self.CACHE_FINGERPRINT if use_binary_cache else self.CACHE_DISABLED
        else:
            mode_val = int(cache_mode)
        self._handle = ctypes.c_void_p(
            self._lib.dss_registry_create(root_or_file_path.encode("utf-8"), mode_val)
        )
        if cache_path:
            self.set_cache_path(cache_path)

    def set_cache_mode(self, mode: int) -> None:
        self._lib.dss_registry_set_cache_mode(self._handle, int(mode))

    def set_cache_path(self, cache_file_path: Optional[str]) -> None:
        encoded = cache_file_path.encode("utf-8") if cache_file_path else b""
        self._lib.dss_registry_set_cache_path(self._handle, encoded)

    def __del__(self):
        if getattr(self, "_handle", None) and self._handle.value:
            self._lib.dss_registry_destroy(self._handle)
            self._handle = ctypes.c_void_p(0)

    def load(self) -> int:
        return int(self._lib.dss_registry_load(self._handle))

    def load_from_path(self, target_path: str) -> int:
        return int(self._lib.dss_registry_load_from_path(self._handle, target_path.encode("utf-8")))

    def load_xml_string(self, xml_content: str) -> bool:
        return bool(self._lib.dss_registry_load_xml_string(self._handle, xml_content.encode("utf-8")))

    def load_idl_string(self, idl_content: str, base_dir: str = ".") -> bool:
        return bool(
            self._lib.dss_registry_load_idl_string(
                self._handle, idl_content.encode("utf-8"), base_dir.encode("utf-8")
            )
        )

    def type_count(self) -> int:
        return int(self._lib.dss_registry_get_type_count(self._handle))

    def create_instance(self, fq_type_name: str) -> DynamicInstance:
        return DynamicInstance.create(self, fq_type_name)


class DssDomainShmStore:
    """Python wrapper for dss::DssDomainShmStore (Shared Memory Multi-Index Container)."""

    def __init__(self, domain_id: int, shm_size: int, registry: DdsTypeRegistry):
        self._lib = registry._lib
        self._reg = registry
        self._handle = ctypes.c_void_p(self._lib.dss_store_create(domain_id, shm_size, registry._handle))
        if not self._handle.value:
            raise RuntimeError(f"Failed to open/create shared memory for domain {domain_id}")

    def __del__(self):
        if getattr(self, "_handle", None) and self._handle.value:
            self._lib.dss_store_destroy(self._handle)
            self._handle = ctypes.c_void_p(0)

    @staticmethod
    def remove_segment(domain_id: int) -> None:
        get_lib().dss_store_remove_segment(domain_id)

    def upsert(self, topic_name: str, inst: DynamicInstance) -> bytes:
        b_topic = topic_name.encode("utf-8")
        sz = inst.calculate_cdr_size()
        buf = (ctypes.c_uint8 * sz)() if sz > 0 else None
        written = self._lib.dss_store_upsert(self._handle, b_topic, inst._handle, buf, sz)
        if written == 0 or buf is None:
            return b""
        return bytes(buf[:written])

    def find_by_key(self, topic_name: str, key_probe: DynamicInstance) -> Optional[DynamicInstance]:
        h = self._lib.dss_store_find_by_key(self._handle, topic_name.encode("utf-8"), key_probe._handle)
        if not h:
            return None
        return DynamicInstance(h, self._lib)

    def find_by_cond(self, topic_name: str, fq_type_name: str, cond_field: str, target_val: Union[str, int]) -> List[DynamicInstance]:
        b_topic = topic_name.encode("utf-8")
        b_type = fq_type_name.encode("utf-8")
        b_field = cond_field.encode("utf-8")

        if isinstance(target_val, int) and not isinstance(target_val, bool):
            cnt = self._lib.dss_store_find_by_cond_int(self._handle, b_topic, b_type, b_field, target_val, None, 0)
            if cnt == 0:
                return []
            arr = (ctypes.c_void_p * cnt)()
            self._lib.dss_store_find_by_cond_int(self._handle, b_topic, b_type, b_field, target_val, arr, cnt)
        else:
            b_val = str(target_val).encode("utf-8")
            cnt = self._lib.dss_store_find_by_cond_str(self._handle, b_topic, b_type, b_field, b_val, None, 0)
            if cnt == 0:
                return []
            arr = (ctypes.c_void_p * cnt)()
            self._lib.dss_store_find_by_cond_str(self._handle, b_topic, b_type, b_field, b_val, arr, cnt)

        return [DynamicInstance(arr[i], self._lib) for i in range(cnt) if arr[i]]

    def get_all(self, topic_name: str, fq_type_name: str) -> List[DynamicInstance]:
        b_topic = topic_name.encode("utf-8")
        b_type = fq_type_name.encode("utf-8")
        cnt = self._lib.dss_store_get_all(self._handle, b_topic, b_type, None, 0)
        if cnt == 0:
            return []
        arr = (ctypes.c_void_p * cnt)()
        self._lib.dss_store_get_all(self._handle, b_topic, b_type, arr, cnt)
        return [DynamicInstance(arr[i], self._lib) for i in range(cnt) if arr[i]]

    def count(self, topic_name: str) -> int:
        return int(self._lib.dss_store_count(self._handle, topic_name.encode("utf-8")))
