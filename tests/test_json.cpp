#include "base/json.hpp"
#include "base/json_value.hpp"

#include "test_framework.hpp"

#include <cmath>
#include <limits>
#include <string>
#include <vector>

using namespace fgb::json;

FGB_TEST(json_escapes_special_characters) {
    std::string out;
    append_escaped(out, "a\"b\\c\nd");
    FGB_CHECK(out == "\"a\\\"b\\\\c\\nd\"");
}

FGB_TEST(json_writer_builds_nested_object) {
    std::string out;
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("ok").boolean(true);
    writer.key("count").integer(3);
    writer.key("ratio").num(0.5, 2);
    writer.key("items").arr_begin().num(1.0, 1).num(2.0, 1).arr_end();
    writer.obj_end();

    const std::string expected = R"({"ok":true,"count":3,"ratio":0.50,"items":[1.0,2.0]})";
    FGB_CHECK(out == expected);
}

FGB_TEST(json_writer_escapes_keys_and_values) {
    std::string out;
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("a\"b").str("x\\y");
    writer.obj_end();
    // 注意这里必须用普通字面量手工转义：内容里同时有引号和反斜杠，
    // 裸字符串 R"(...)" 会在 ")" 处提前结束
    const std::string expected = "{\"a\\\"b\":\"x\\\\y\"}";
    FGB_CHECK(out == expected);
}

FGB_TEST(json_field_string_array_reads_capabilities) {
    const std::string text = R"({
  "Capabilities": ["expression", "gaze"],
  "RoleHint": "gaze"
})";
    std::vector<std::string> values;
    FGB_CHECK(field_string_array(text, "Capabilities", values));
    FGB_CHECK(values.size() == 2);
    if (values.size() == 2) {
        FGB_CHECK(values[0] == "expression");
        FGB_CHECK(values[1] == "gaze");
    }
    FGB_CHECK(!field_string_array(text, "Missing", values));
}

FGB_TEST(json_field_readers) {
    // 故意带上缩进、换行、以及 null：VRCFT 的 module.json 就长这样
    const std::string text = R"({
  "ModuleName": "VRCFTPicoModule",
  "Version": "0.1.11",
  "FileHash": null,
  "Downloads": 0,
  "IsLocal": true
})";

    std::string name;
    FGB_CHECK(field_string(text, "ModuleName", name));
    FGB_CHECK(name == "VRCFTPicoModule");

    double downloads = 42.0;
    FGB_CHECK(field_number(text, "Downloads", downloads));
    FGB_CHECK(downloads == 0.0);

    bool local = false;
    FGB_CHECK(field_bool(text, "IsLocal", local));
    FGB_CHECK(local);

    // null 不算字符串值；找不到的键也不能猜
    FGB_CHECK(!field_string(text, "FileHash", name));
    FGB_CHECK(!field_string(text, "Nope", name));
    FGB_CHECK(!field_number(text, "ModuleName", downloads));
}

FGB_TEST(json_writer_sanitizes_non_finite_and_large_numbers) {
    std::string out;
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("nan").num(std::numeric_limits<double>::quiet_NaN(), 2);
    writer.key("pos_inf").num(std::numeric_limits<double>::infinity(), 2);
    writer.key("neg_inf").num(-std::numeric_limits<double>::infinity(), 2);
    writer.key("huge").num(1e100, 2);
    writer.obj_end();

    Value parsed;
    std::string error;
    FGB_CHECK(parse(out, parsed, error));
    FGB_CHECK(out.find("nan") != std::string::npos);
    FGB_CHECK(out.find(":0,") != std::string::npos);
    const Value* nan_v = parsed.find("nan");
    const Value* inf_v = parsed.find("pos_inf");
    const Value* ninf_v = parsed.find("neg_inf");
    const Value* huge_v = parsed.find("huge");
    FGB_CHECK(nan_v != nullptr && nan_v->is_number() && nan_v->number == 0.0);
    FGB_CHECK(inf_v != nullptr && inf_v->is_number() && inf_v->number == 0.0);
    FGB_CHECK(ninf_v != nullptr && ninf_v->is_number() && ninf_v->number == 0.0);
    FGB_CHECK(huge_v != nullptr && huge_v->is_number() && huge_v->number > 1e90);
}

FGB_TEST(json_field_readers_ignore_nested_and_string_decoy_keys) {
    const std::string text =
        "{\"message\":\"\\\"type\\\":\\\"quit\\\"\",\"nested\":{\"type\":\"inner\"},\"type\":\"ping\","
        "\"lines\":[\"a\\nb\",\"c\\td\",\"e\\rf\"]}";
    std::string type;
    FGB_CHECK(field_string(text, "type", type));
    FGB_CHECK(type == "ping");

    std::vector<std::string> lines;
    FGB_CHECK(field_string_array(text, "lines", lines));
    FGB_CHECK(lines.size() == 3);
    if (lines.size() == 3) {
        FGB_CHECK(lines[0] == "a\nb");
        FGB_CHECK(lines[1] == "c\td");
        FGB_CHECK(lines[2] == "e\rf");
    }
}

FGB_TEST(json_value_rejects_unpaired_utf16_surrogates) {
    Value parsed;
    std::string error;
    FGB_CHECK(!parse("\"\\uD800\"", parsed, error));
    FGB_CHECK(!parse("\"\\uD800abc\"", parsed, error));
    FGB_CHECK(!parse("\"\\uDC00\"", parsed, error));
    FGB_CHECK(parse("\"\\uD83D\\uDE00\"", parsed, error));
    FGB_CHECK(parsed.is_string() && parsed.string == "\xF0\x9F\x98\x80");
}
