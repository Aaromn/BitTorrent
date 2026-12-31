#pragma once
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace bencode {
    struct Value;
    using Int = int64_t;
    using String = std::string;
    using List = std::vector<Value>;
    using Dict = std::map<std::string, Value>;  // keeps keys sorted

    struct Value {
        std::variant<Int, String, List, Dict> data;

        Value() : data(Int{0}) {}
        Value(Int i) : data(i) {}
        Value(int i) : data(Int{i}) {}
        Value(String s) : data(std::move(s)) {}
        Value(const char* s) : data(String(s)) {}
        Value(List l) : data(std::move(l)) {}
        Value(Dict d) : data(std::move(d)) {}

        bool is_int() const { return std::holds_alternative<Int>(data); }
        bool is_string() const { return std::holds_alternative<String>(data); }
        bool is_list() const { return std::holds_alternative<List>(data); }
        bool is_dict() const { return std::holds_alternative<Dict>(data); }

        // Throw bencode::Error if the type is wrong
        Int as_int() const;
        const String& as_string() const;
        const List& as_list() const;
        const Dict& as_dict() const;

        // Dictionary helpers
        const Value* find(const std::string& key) const;
        const Value& at(const std::string& key) const;  // throws if missing
    };

    class Error : public std::runtime_error {
    public:
        using std::runtime_error::runtime_error;
    };

    // Decode exactly one value spanning the whole input
    Value decode(std::string_view input);

    // Encode a value to its bencoded form
    std::string encode(const Value& v);

    // Return the raw bencoded bytes of `key`'s value inside a top-level dictionary
    std::string_view raw_dict_value(std::string_view input, const std::string& key);

    // Streaming decoder
    class Decoder {
    public:
        explicit Decoder(std::string_view input) : in_(input) {}

        Value parse_value();
        String parse_string();
        Int parse_int();

        size_t pos() const { return pos_; }
        bool at_end() const { return pos_ >= in_.size(); }
        char peek() const;

    private:
        char next();
        void expect(char c);
        List parse_list();
        Dict parse_dict();

        std::string_view in_;
        size_t pos_ = 0;
        int depth_ = 0;
        static constexpr int kMaxDepth = 512;  // guard against stack overflow
    };
}