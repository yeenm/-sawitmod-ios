#pragma once

#include <cstddef>
#include <string>

// ============================================================================
//  EndpointObf.h — 验证服务器地址（编译期密文，运行时解码）
//
//  为什么不用明文 / 也不用宏注入：
//    · 明文写在这里 -> 任何拿到源码或拿 strings 扫 so 的人都能看到源站地址；
//    · 只用编译宏注入 -> 源码干净了，但编出来的 .so 里仍是明文 IP/域名。
//  这里沿用「修复版本」项目里已经跑熟的做法：XOR 密文数组 + 运行时异或还原，
//  明文 host 既不出现在源码里，也不出现在 .so 的数据段里（strings 扫不到）。
//
//  想换服务器：
//    · 临时换（不用重打包）：游戏工作目录放 PetitServer.cfg，写 base=https://...
//    · 永久换：重新生成本文件里的 enc[]（明文与 key 异或），保持长度一致即可
// ============================================================================
namespace endpoint {

inline std::string Host() {
    static const unsigned char enc[] = {
        0xCB, 0x70, 0x37, 0x8E, 0xB5, 0x46, 0x04, 0x94, 0x00, 0xB7, 0x3E, 0xFA, 0x4E
    };
    static const unsigned char key[] = {
        0xA7, 0x1C, 0x53, 0xE8, 0x9B, 0x24, 0x6D, 0xF0,
        0x3A, 0x85, 0x0E, 0xC2, 0x79, 0xB4, 0x11, 0x5F
    };
    std::string out;
    out.resize(sizeof(enc));
    for (std::size_t i = 0; i < sizeof(enc); ++i) {
        out[i] = static_cast<char>(enc[i] ^ key[i % sizeof(key)]);
    }
    return out;
}

// 带协议前缀的基址（https://host:port）
inline std::string Base() {
    return "https://" + Host();
}

}  // namespace endpoint
