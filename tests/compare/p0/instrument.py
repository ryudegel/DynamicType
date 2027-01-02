"""Add probes to build-tree copies. Refuse a changed or ambiguous source site."""
from pathlib import Path
from argparse import ArgumentParser


def replace(text, old, new, count=1):
    if text.count(old) != count:
        raise ValueError(f"Recheck P0 measurement site: {old!r}")
    return text.replace(old, new)


def part(text, start, stop, edit):
    """Restrict each edit to the tested overload."""
    first = text.index(start)
    last = text.index(stop, first + len(start))
    return text[:first] + edit(text[first:last]) + text[last:]


def timed(text, **expressions):
    for phase, expr in expressions.items():
        text = replace(text, expr, f"p0::measure(p0::{phase}, [&] {{ return {expr}; }})")
    return text


def client_header(text):
    text = part(text, ">> find_by_cond(", "return find_by_cond_slot(",
                lambda s: timed(s, Encode="build_cond_key_for_type(fq_type_name, cond_field_name, target_value, slot)"))
    fast = "detail::decode_record(" in text
    if fast:
        if "bool read_split_key(" in text:
            text = part(text, "bool find_by_key_static(", "bool erase_by_key_static(",
                        lambda s: timed(s, Decode="out_obj.dss_take_indexed(header, bytes)"))
        text = part(text, "bool find_by_key_static(", "bool erase_by_key_static(",
                    lambda s: timed(s, Encode="key_probe.dss_key_into(key)",
                                    Decode="out_obj.dss_read_indexed(bytes.data(), bytes.size())"))
        text = part(text, "size_t find_by_cond_static(", "size_t for_each_by_cond_static(",
                    lambda s: timed(s, Decode="item.dss_take_indexed(headers.at(i), bytes)"))
        if "auto& item{out_list.emplace_back()}" not in text:
            text = part(text, "size_t find_by_cond_static(", "size_t for_each_by_cond_static(",
                        lambda s: timed(s, Decode="item.dss_read_indexed(bytes.data(), bytes.size())"))
    primary = ("detail::decode_record(out_obj, raw_cdr.data(), raw_cdr.size())" if fast
               else "out_obj.from_cdr_buffer(raw_cdr.data(), raw_cdr.size())")
    text = part(text, "bool find_by_key_static(", "bool erase_by_key_static(",
                lambda s: timed(s, Encode="key_probe.extract_composite_key_bytes()",
                                Decode=primary))
    decode = ("detail::decode_record(item, bytes.data(), bytes.size())" if fast
              else "item.from_cdr_buffer(data, len)")
    if "auto& item{out_list.emplace_back()}" in text:
        text = replace(text, "out_list.emplace_back()",
                       "p0::measure(p0::Append, [&]() -> auto& { return out_list.emplace_back(); })")
    return part(text, "size_t find_by_cond_static(", "size_t for_each_by_cond_static(",
                lambda s: timed(s, Decode=decode,
                                Append="out_list.push_back(std::move(item))"))


def boost_store(text):
    signature = "fast_byte_range_hash(const uint8_t* data, std::size_t len) noexcept {"
    text = replace(text, signature, signature + "\n    const p0::Scope hashScope{p0::Hash};")

    def index(s):
        # Scope includes the topic resolution and the walk, but the Scope
        # accounting excludes nested hash, decode, copy and allocation probes.
        s = replace(s, "CShmRobustLockGuard lock(impl_->shm_mutex);",
                    "p0::Guard lock(impl_->shm_mutex);\n    const p0::Scope indexScope{p0::Index};")
        return s

    text = part(text, "bool DssDomainShmStore::get_raw_cdr_by_key(", "bool DssDomainShmStore::find_by_key(",
                lambda s: timed(index(s), Copy="out_cdr.assign(it->cdr_payload_bytes.begin(), it->cdr_payload_bytes.end())"))
    text = part(text, "bool DssDomainShmStore::find_by_key(", "std::shared_ptr<CDynamicInstance> DssDomainShmStore::find_by_key(",
                lambda s: timed(index(s), SchemaCheck="impl_->verify_schema_for_read(topic_name, key_probe.schema->fq_name)",
                                Encode="key_probe.extract_composite_key_bytes()",
                                Decode="out_reusable_inst.from_cdr_buffer(it->cdr_payload_bytes.data(), it->cdr_payload_bytes.size())"))
    text = part(text, "size_t DssDomainShmStore::for_each_raw_cdr_by_cond_slot(",
                "bool DssDomainShmStore::find_first_raw_cdr_by_cond_slot(", index)
    return part(text, "DssDomainShmStore::find_by_cond_slot(", "DssDomainShmStore::get_all_raw_cdr(",
                lambda s: timed(index(s), SchemaCheck="impl_->verify_schema_for_read(topic_name, fq_type_name)",
                                Create="CDynamicInstance::create(*impl_->registry, fq_type_name)",
                                Decode="inst->from_cdr_buffer(it->cdr_payload_bytes.data(), it->cdr_payload_bytes.size())",
                                Append="results.push_back(std::move(inst))"))


def native_store(text):
    def guard(s):
        return replace(s, "const CShmRobustLockGuard guard", "const p0::Guard guard")

    text = part(text, "Instances collect(", "DssDomainShmStore::DssDomainShmStore(",
                lambda s: timed(s, Decode="value->from_snapshot(head->data(), head->size(), bytes, profile)",
                                Create="std::make_shared<CDynamicInstance>(*prototype)"))
    schema = ("compatible(topic, registry, type, column)" if "compatible(topic, registry, type, column)" in text
              else "compatible(topic, registry, type)")
    text = part(text, "Instances collect(", "DssDomainShmStore::DssDomainShmStore(",
                lambda s: timed(guard(s), SchemaCheck=schema,
                                Create="CDynamicInstance::create(*registry, type)",
                                Decode="value->from_cdr_buffer(bytes, profile)",
                                Append="values.push_back(std::move(value))"))
    if "bool DssDomainShmStore::read_split_key(" in text:
        text = part(text, "bool DssDomainShmStore::read_split_key(",
                    "bool DssDomainShmStore::get_raw_cdr_by_key(", guard)
    text = part(text, "bool DssDomainShmStore::get_raw_cdr_by_key(", "bool DssDomainShmStore::find_by_key(", guard)

    def key(s):
        # Include all schema checks for both input and output registries.
        start = "if ((key.schema == nullptr)"
        end = "key.extract_key_into(lease.key())"
        s = replace(s, start, "{ const p0::Scope schemaScope{p0::SchemaCheck};\n        " + start)
        s = replace(s, end, "}\n        " + end)
        if "out.reusable_word_tail()" in s:
            s = timed(s, Decode="out.from_snapshot(frame.data, header.length, *tail, impl_->profile)",
                      Copy="std::memcpy(tail->data(), frame.data + header.length, tail->size())")
        return timed(guard(s), Encode=end,
                     Decode="out.from_snapshot(header.bytes.data(), header.length, bytes, impl_->profile)")

    text = part(text, "bool DssDomainShmStore::find_by_key(", "std::shared_ptr<CDynamicInstance> DssDomainShmStore::find_by_key(", key)
    text = part(text, "void DssDomainShmStore::visit_static_rows(",
                "std::size_t DssDomainShmStore::visit_condition_rows(", guard)
    return part(text, "std::size_t DssDomainShmStore::visit_condition_rows(",
                "DssDomainShmStore::find_first_raw_cdr_by_cond_slot(", guard)


def native_table(text):
    def select(s):
        s = replace(s, "recover();", "const p0::Scope indexScope{p0::Index};\n    recover();")
        s = replace(s, "if (count > many->size())",
                    "const p0::Scope copyScope{p0::Copy};\n                if (count > many->size())")
        return timed(s, Hash="query(topic, column, view(value))", Copy="body(page, row, *first, prefixOut)")
    return part(text, "std::size_t Table::select(", "std::size_t Table::erase(", select)


def generate(source, keys, output, backend):
    origin = source / "src"
    overlay = {
        "DssShmDataStore.h": client_header((source / "include/DssShmDataStore.h").read_text(encoding="utf-8")),
    }
    store = (origin / "DssShmDataStore.cpp").read_text(encoding="utf-8")
    if backend == "boost":
        overlay["DssShmDataStore.cpp"] = boost_store(store)
    else:
        overlay["DssShmDataStore.cpp"] = native_store(store)
        overlay["NativeTable.cpp"] = native_table((origin / "NativeTable.cpp").read_text(encoding="utf-8"))
    signature = "make_cond_key_zone(const int32_t& val) {"
    overlay["Keys.hpp"] = replace(keys.read_text(encoding="utf-8"), signature,
                                  signature + "\n        const p0::Scope encodeScope{p0::Encode};", 5)
    output.mkdir(parents=True, exist_ok=True)
    for name, text in overlay.items():
        (output / name).write_text('#include "trace.hpp"\n' + text, encoding="utf-8")


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    for arg in ("source", "keys", "output"):
        parser.add_argument(arg, type=Path)
    parser.add_argument("backend", choices=("boost", "native"))
    args = parser.parse_args()
    generate(args.source, args.keys, args.output, args.backend)
