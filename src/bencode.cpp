#include "bencode.hpp"

namespace bencode {
    // Value accessors
    Int Value::as_int() const {
        if (auto p = std::get_if<Int>(&data)) 
            return *p;

        throw Error("bencode: expected integer");
    }

    const String& Value::as_string() const {
        if (auto p = std::get_if<String>(&data)) 
            return *p;

        throw Error("bencode: expected string");
    }

    const List& Value::as_list() const {
        if (auto p = std::get_if<List>(&data)) 
            return *p;

        throw Error("bencode: expected list");
    }

    const Dict& Value::as_dict() const {
        if (auto p = std::get_if<Dict>(&data)) 
            return *p;

        throw Error("bencode: expected dictionary");
    }

    const Value* Value::find(const std::string& key) const {
        auto p = std::get_if<Dict>(&data);
        if (!p) 
            return nullptr;

        auto it = p->find(key);
        return it == p->end() ? nullptr : &it->second;
    }

    const Value& Value::at(const std::string& key) const {
        const Value* v = find(key);
        if (!v) 
            throw Error("bencode: missing key '" + key + "'");

        return *v;
    }

    // Decoder
    char Decoder::peek() const {
        if (pos_ >= in_.size()) 
            throw Error("bencode: unexpected end of input");

        return in_[pos_];
    }

    char Decoder::next() {
        char c = peek();
        ++pos_;
        return c;
    }

    void Decoder::expect(char c) {
        if (next() != c)
            throw Error(std::string("bencode: expected '") + c + "' at offset " + std::to_string(pos_ - 1));
    }

    Value Decoder::parse_value() {
        if (++depth_ > kMaxDepth) 
            throw Error("bencode: nesting too deep");
        Value v;
        char c = peek();

        if (c == 'i') {
            v = Value(parse_int());
        } else if (c == 'l') {
            v = Value(parse_list());
        } else if (c == 'd') {
            v = Value(parse_dict());
        } else if (c >= '0' && c <= '9') {
            v = Value(parse_string());
        } else {
            throw Error("bencode: invalid type byte at offset " + std::to_string(pos_));
        }

        --depth_;
        return v;
    }

    // i<digits>e. Rejects leading zeros ("i03e") and negative zero ("i-0e")
    Int Decoder::parse_int() {
        expect('i');
        size_t start = pos_;
        bool neg = false;
        if (peek() == '-') {
            neg = true;
            ++pos_;
        }

        size_t digits_start = pos_;
        Int value = 0;
        while (peek() != 'e') {
            char c = next();
            if (c < '0' || c > '9') 
                throw Error("bencode: bad digit in integer");

            int d = c - '0';
            // Overflow check
            if (value > (INT64_MAX - d) / 10) 
                throw Error("bencode: integer overflow");

            value = value * 10 + d;
        }

        size_t ndigits = pos_ - digits_start;
        if (ndigits == 0) 
            throw Error("bencode: empty integer");

        if (in_[digits_start] == '0' && (ndigits > 1 || neg)) {
            throw Error("bencode: invalid integer at offset " + std::to_string(start));
        }

        expect('e');
        return neg ? -value : value;
    }

    // <length>:<bytes>
    String Decoder::parse_string() {
        size_t len = 0;
        size_t digits_start = pos_;
        while (peek() != ':') {
            char c = next();
            if (c < '0' || c > '9') 
                throw Error("bencode: bad string length");

            len = len * 10 + static_cast<size_t>(c - '0');
            if (len > in_.size()) 
                throw Error("bencode: string length exceeds input");
        }

        if (pos_ == digits_start) 
            throw Error("bencode: empty string length");

        if (in_[digits_start] == '0' && pos_ - digits_start > 1) {
            throw Error("bencode: leading zero in string length");
        }

        expect(':');
        if (in_.size() - pos_ < len) 
            throw Error("bencode: string runs past end of input");

        String s(in_.substr(pos_, len));
        pos_ += len;
        return s;
    }

    List Decoder::parse_list() {
        expect('l');
        List out;
        while (peek() != 'e') 
            out.push_back(parse_value());

        expect('e');
        return out;
    }

    Dict Decoder::parse_dict() {
        expect('d');
        Dict out;
        while (peek() != 'e') {
            String key = parse_string();
            out[std::move(key)] = parse_value();
        }

        expect('e');
        return out;
    }

    Value decode(std::string_view input) {
        Decoder d(input);
        Value v = d.parse_value();
        if (!d.at_end()) 
            throw Error("bencode: trailing data after value");
        
        return v;
    }

    std::string_view raw_dict_value(std::string_view input, const std::string& key) {
        Decoder d(input);
        if (d.peek() != 'd') 
            throw Error("bencode: top-level value is not a dictionary");

        // Step past the 'd' by decoding keys/values one at a time
        Decoder walker(input.substr(1));
        while (walker.peek() != 'e') {
            String k = walker.parse_string();
            size_t start = walker.pos();
            walker.parse_value();
            size_t end = walker.pos();
            if (k == key) 
                return input.substr(1 + start, end - start);
        }

        throw Error("bencode: key '" + key + "' not found");
    }

    // Encoder
    static void encode_into(const Value& v, std::string& out) {
        if (auto i = std::get_if<Int>(&v.data)) {
            out += 'i';
            out += std::to_string(*i);
            out += 'e';
        } else if (auto s = std::get_if<String>(&v.data)) {
            out += std::to_string(s->size());
            out += ':';
            out += *s;
        } else if (auto l = std::get_if<List>(&v.data)) {
            out += 'l';
            for (const auto& item : *l) encode_into(item, out);
            out += 'e';
        } else if (auto d = std::get_if<Dict>(&v.data)) {
            out += 'd';
            for (const auto& [k, val] : *d) {  // Iterate in sorted byte order
                out += std::to_string(k.size());
                out += ':';
                out += k;
                encode_into(val, out);
            }

            out += 'e';
        }
    }

    std::string encode(const Value& v) {
        std::string out;
        encode_into(v, out);
        return out;
    }
}