# String encodings

## String channel samples

The `cf_string` channel format (`cft_string` in C) carries variable-length byte sequences. liblsl preserves the bytes supplied by the outlet. Applications and language bindings choose how to interpret them.

Use UTF-8 for text exchanged between languages. `pylsl` encodes Python `str` samples as UTF-8 when sending them and decodes received samples as UTF-8 by default. A C++ inlet receiving `你好，世界` from Python gets the UTF-8 bytes in a `std::string`. Interpret the bytes as UTF-8 and convert them if a local text API requires a different encoding.

C++ `std::string` sample overloads carry the length of each value. In C, use `lsl_push_sample_buf` and `lsl_pull_sample_buf`, or their chunk equivalents, for binary values or values with embedded NUL bytes. The lengths count bytes. The C `*_str` functions use NUL-terminated strings.

## Stream metadata

Supply UTF-8 for stream names, types, source IDs, and text passed through the XML element API. liblsl uses pugixml's narrow-character API and serializes stream metadata as UTF-8 XML, but it neither converts nor checks the text: the caller is responsible for supplying valid UTF-8. The XML rules for names and text also apply.

Resolve queries need UTF-8 too. The values passed to `resolve_stream()` and the strings in predicates are compared with the metadata byte by byte, so a non-ASCII name in another encoding won't match.

## Local configuration paths

`lsl_set_config_filename()` opens a local file using the platform's narrow-character file APIs. Pass the path in the encoding expected by those APIs. On Windows this depends on the C runtime's narrow filename handling. For a portable configuration, use an ASCII path or pass the configuration text directly with `lsl_set_config_content()`. See [Configuration](configuration.md) for when to call these functions.
