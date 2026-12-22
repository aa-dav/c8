// Portable TAP validator for the C8 test suite.
//
// Modes:
//   tapcheck hello  <file.tap> <file.bin> <file.asm>
//   tapcheck origin <file.tap> <expected-origin>
//   tapcheck blocks <file.tap> <expected-count>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

struct Block {
    uint8_t flag = 0;
    std::vector<uint8_t> data;
};

bool readFile(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    in.seekg(0, std::ios::end);
    std::streamoff n = in.tellg();
    if (n < 0) return false;
    in.seekg(0, std::ios::beg);
    out.resize((size_t)n);
    if (n && !in.read((char*)out.data(), n)) return false;
    return true;
}

bool readTap(const std::string& path, std::vector<Block>& blocks,
             std::string& error) {
    std::vector<uint8_t> bytes;
    if (!readFile(path, bytes)) {
        error = "cannot read " + path;
        return false;
    }
    size_t pos = 0;
    while (pos + 2 <= bytes.size()) {
        uint32_t len = bytes[pos] | ((uint32_t)bytes[pos + 1] << 8);
        if (pos + 2 + len > bytes.size()) {
            error = "truncated TAP block";
            return false;
        }
        Block b;
        b.flag = bytes[pos + 2];
        if (len > 2) {
            b.data.assign(bytes.begin() + (ptrdiff_t)(pos + 3),
                          bytes.begin() + (ptrdiff_t)(pos + len + 1));
        }
        uint8_t x = b.flag;
        for (uint8_t v : b.data) x ^= v;
        if (x != bytes[pos + 1 + len]) {
            error = "bad TAP checksum";
            return false;
        }
        blocks.push_back(std::move(b));
        pos += 2 + len;
    }
    if (pos != bytes.size()) {
        error = "trailing bytes in TAP";
        return false;
    }
    return true;
}

uint16_t u16le(const std::vector<uint8_t>& d, size_t off) {
    return (uint16_t)(d[off] | ((uint16_t)d[off + 1] << 8));
}

bool basicNumber(const std::vector<uint8_t>& body, size_t& i, int& value) {
    size_t start = i;
    while (i < body.size() && body[i] >= '0' && body[i] <= '9') ++i;
    if (i == start || i >= body.size() || body[i] != 0x0E) return false;
    if (i + 6 > body.size()) return false;
    value = body[i + 3] | ((int)body[i + 4] << 8);
    if (body[i + 2] != 0) value -= 65536;
    i += 6;
    return true;
}

int failures = 0;

bool check(bool ok, const std::string& message) {
    if (!ok) {
        std::cout << "FAIL " << message << "\n";
        ++failures;
    }
    return ok;
}

int checkHello(const std::string& tapPath, const std::string& binPath,
               const std::string& asmPath) {
    (void)asmPath;
    std::vector<Block> blocks;
    std::string error;
    if (!readTap(tapPath, blocks, error)) {
        check(false, "TAP: " + error);
        return 1;
    }
    if (!check(blocks.size() == 4, "expected 4 tape blocks")) return 1;

    const auto& basicHeader = blocks[0].data;
    const auto& basicData = blocks[1].data;
    const auto& codeHeader = blocks[2].data;
    const auto& codeData = blocks[3].data;
    check(blocks[0].flag == 0x00, "BASIC header flag");
    check(!basicHeader.empty() && basicHeader[0] == 0x00, "BASIC header type");
    check(blocks[1].flag == 0xFF, "BASIC data flag");
    if (basicHeader.size() < 17 || codeHeader.size() < 17 ||
        basicData.size() < 5)
        return failures ? 1 : 0;

    int basicLen = u16le(basicHeader, 11);
    int basicAutostart = u16le(basicHeader, 13);
    int basicVars = u16le(basicHeader, 15);
    check(basicAutostart == 10, "BASIC autostart line is not 10");
    check(basicLen == (int)basicData.size(), "BASIC header length mismatch");
    check(basicVars == (int)basicData.size(), "BASIC variables length mismatch");
    check(basicData[0] == 0x00 && basicData[1] == 0x0A, "line number is not 10");
    int lineLen = u16le(basicData, 2);
    check(lineLen + 4 == (int)basicData.size(), "line length does not cover the data");
    std::vector<uint8_t> body(basicData.begin() + 4, basicData.end());
    check(!body.empty() && body.back() == 0x0D, "line does not end with ENTER");

    size_t i = 0;
    check(i < body.size() && body[i] == 0xFD, "missing CLEAR token");
    if (i < body.size()) ++i;
    int clearValue = 0;
    bool okClear = basicNumber(body, i, clearValue);
    check(okClear, "CLEAR number is malformed");
    if (okClear) {
        check(i < body.size() && body[i] == 0x3A, "missing ':' after CLEAR");
        if (i < body.size()) ++i;
        check(i < body.size() && body[i] == 0xEF, "missing LOAD token");
        if (i < body.size()) ++i;
        check(i + 1 < body.size() && body[i] == 0x22 && body[i + 1] == 0x22,
              "missing empty filename");
        i += 2;
        check(i < body.size() && body[i] == 0xAF, "missing CODE token");
        if (i < body.size()) ++i;
        check(i < body.size() && body[i] == 0x3A, "missing ':' before RANDOMIZE");
        if (i < body.size()) ++i;
        check(i < body.size() && body[i] == 0xF9, "missing RANDOMIZE token");
        if (i < body.size()) ++i;
        check(i < body.size() && body[i] == 0xC0, "missing USR token");
        if (i < body.size()) ++i;
    }
    int runValue = 0;
    bool okRun = basicNumber(body, i, runValue);
    check(okRun, "USR number is malformed");
    check(i == body.size() - 1, "unexpected bytes after USR address");

    check(blocks[2].flag == 0x00, "CODE header flag");
    check(!codeHeader.empty() && codeHeader[0] == 0x03, "CODE header type");
    int codeLen = u16le(codeHeader, 11);
    int origin = u16le(codeHeader, 13);
    int codeParam = u16le(codeHeader, 15);
    check(codeLen == (int)codeData.size(), "CODE header length mismatch");
    check(codeParam == 32768, "CODE header second parameter");
    check(clearValue == origin - 1, "CLEAR address is not origin-1");
    check(runValue == origin, "USR address is not the load address");
    int progEnd = 23755 + basicLen;
    int reserve = origin - progEnd;
    check(origin == 0x5E20, "default origin is not 0x5E20");
    check(reserve >= 300, "reserve is less than 300 bytes");

    std::vector<uint8_t> bin;
    if (!check(readFile(binPath, bin), "cannot read bin file")) return 1;
    check(bin.size() == codeData.size() && bin == codeData,
          "CODE payload differs from the .bin file");

    if (failures == 0) {
        std::cout << "  tap: origin " << origin << ", basic " << basicLen
                  << " bytes, code " << codeLen << " bytes, reserve "
                  << reserve << "\n";
    }
    return failures ? 1 : 0;
}

int checkOrigin(const std::string& tapPath, int expectedOrigin) {
    std::vector<Block> blocks;
    std::string error;
    if (!readTap(tapPath, blocks, error)) {
        check(false, "TAP: " + error);
        return 1;
    }
    if (!check(blocks.size() == 4, "explicit-org TAP block count")) return 1;
    const auto& basicData = blocks[1].data;
    const auto& codeHeader = blocks[2].data;
    if (basicData.size() < 5 || codeHeader.size() < 17) return 1;
    int origin = u16le(codeHeader, 13);
    check(origin == expectedOrigin, "explicit origin in CODE header is wrong");
    std::vector<uint8_t> body(basicData.begin() + 4, basicData.end());
    size_t i = 0;
    check(i < body.size() && body[i] == 0xFD, "explicit-org loader has no CLEAR");
    if (i < body.size()) ++i;
    int clearValue = 0;
    bool okClear = basicNumber(body, i, clearValue);
    check(okClear, "explicit-org CLEAR is malformed");
    if (okClear) {
        i += 8;
        int runValue = 0;
        bool okRun = basicNumber(body, i, runValue);
        check(okRun, "explicit-org USR is malformed");
        if (okRun) {
            check(clearValue == expectedOrigin - 1, "explicit-org CLEAR is wrong");
            check(runValue == expectedOrigin, "explicit-org USR is wrong");
        }
    }
    return failures ? 1 : 0;
}

int checkBlocks(const std::string& tapPath, int expected) {
    std::vector<Block> blocks;
    std::string error;
    if (!readTap(tapPath, blocks, error)) {
        check(false, "TAP: " + error);
        return 1;
    }
    check((int)blocks.size() == expected, "zxio TAP block count");
    return failures ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage: tapcheck hello|origin|blocks ...\n";
        return 2;
    }
    std::string mode = argv[1];
    if (mode == "hello" && argc == 5)
        return checkHello(argv[2], argv[3], argv[4]);
    if (mode == "origin" && argc == 4)
        return checkOrigin(argv[2], std::atoi(argv[3]));
    if (mode == "blocks" && argc == 4)
        return checkBlocks(argv[2], std::atoi(argv[3]));
    std::cerr << "usage: tapcheck hello|origin|blocks ...\n";
    return 2;
}
