#include "netherlink/common/bytes.hpp"
#include "netherlink/common/error.hpp"
#include "test_support.hpp"

#include <set>
#include <string>

namespace {

void errorCodesRoundTrip() {
    std::set<std::string_view> names;
    for (const auto code : nl::allErrorCodes()) {
        const auto name = nl::toString(code);
        CHECK(names.insert(name).second); // 名称不重复
        CHECK(nl::errorCodeFromString(name) == code);
    }
    CHECK(!nl::errorCodeFromString("no_such_code").has_value());
    CHECK(nl::toString(nl::ErrorCode::device_offline) == "device_offline");
}

void resultBasics() {
    nl::Result<int> good = 42;
    CHECK(good.ok());
    CHECK(good.value() == 42);

    nl::Result<int> bad = nl::makeError(nl::ErrorCode::timeout, "late");
    CHECK(!bad.ok());
    CHECK(bad.error().code == nl::ErrorCode::timeout);

    nl::Result<void> none;
    CHECK(none.ok());
    nl::Result<void> failed = nl::makeError(nl::ErrorCode::needs_user_action, "unlock the phone");
    CHECK(!failed.ok());
    CHECK(failed.error().needsUserAction);
}

void bigEndian() {
    nl::Bytes bytes;
    nl::appendU32BE(bytes, 0x01020304U);
    CHECK(bytes.size() == 4);
    CHECK(bytes[0] == 0x01 && bytes[3] == 0x04);
    CHECK(nl::readU32BE(bytes) == 0x01020304U);
}

void utf8Validation() {
    CHECK(nl::isValidUtf8("plain ascii"));
    CHECK(nl::isValidUtf8("\xE4\xB8\xAD\xE6\x96\x87"));         // 中文
    CHECK(nl::isValidUtf8("\xF0\x9F\x98\x80"));                 // emoji
    CHECK(!nl::isValidUtf8("\xC0\xAF"));                        // 超长编码
    CHECK(!nl::isValidUtf8("\xED\xA0\x80"));                    // 代理区
    CHECK(!nl::isValidUtf8("\xE4\xB8"));                        // 截断
    CHECK(!nl::isValidUtf8("\xFF"));
}

void encodings() {
    CHECK(nl::toHex(nl::asBytes("\x01\xab")) == "01ab");
    CHECK(nl::toBase64(nl::asBytes("")) == "");
    CHECK(nl::toBase64(nl::asBytes("f")) == "Zg==");
    CHECK(nl::toBase64(nl::asBytes("fo")) == "Zm8=");
    CHECK(nl::toBase64(nl::asBytes("foo")) == "Zm9v");
    CHECK(nl::toBase64(nl::asBytes("foobar")) == "Zm9vYmFy");
    for (const std::string_view text : {"", "f", "fo", "foo", "foob", "fooba", "foobar"}) {
        const auto decoded = nl::fromBase64(nl::toBase64(nl::asBytes(text)));
        CHECK(decoded && nl::asText(*decoded) == text);
    }
    CHECK(!nl::fromBase64("Zm9"));     // 长度不是 4 的倍数
    CHECK(!nl::fromBase64("Zm9!"));    // 非法字符
    CHECK(!nl::fromBase64("Z=9v"));    // 补齐符号不在末尾
    CHECK(!nl::fromBase64("Zg==Zm9v")); // 补齐只能出现在最后一组

    nl::ContentHasher empty;
    CHECK(empty.hex() == "cbf29ce484222325"); // FNV-1a 64 的已知值
    nl::ContentHasher a;
    a.update(nl::asBytes("a"));
    CHECK(a.hex() == "af63dc4c8601ec8c");
    nl::ContentHasher split;
    split.update(nl::asBytes("fo"));
    split.update(nl::asBytes("obar"));
    nl::ContentHasher whole;
    whole.update(nl::asBytes("foobar"));
    CHECK(split.hex() == whole.hex());
}

} // namespace

int main() {
    errorCodesRoundTrip();
    resultBasics();
    bigEndian();
    utf8Validation();
    encodings();
    return nl::test::finish("common_tests");
}
