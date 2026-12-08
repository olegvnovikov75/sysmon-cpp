#ifndef JSON_MINI_H
#define JSON_MINI_H
// v2.4: читатель json вынесен из api.cpp — им же читается файл правил разбора
// (sysmon-parse.json), чтобы код sysmon не менялся при смене формата логов.
#include <string>
#include <vector>
#include <map>
#include <cctype>
#include <cstdlib>

namespace jsonmini {


struct JVal {
    enum T { NUL, NUM, STR, ARR, OBJ } t = NUL;
    double num = 0.0;
    std::string str;
    std::vector<JVal> arr;
    std::vector<std::pair<std::string, JVal>> obj;

    const JVal* find(const std::string& k) const {
        for (const auto& kv : obj) if (kv.first == k) return &kv.second;
        return nullptr;
    }
    double getnum(const std::string& k, double dflt) const {
        const JVal* v = find(k);
        return (v && v->t == NUM) ? v->num : dflt;
    }
    std::string getstr(const std::string& k) const {
        const JVal* v = find(k);
        return (v && v->t == STR) ? v->str : "";
    }
};

class JParser {
public:
    explicit JParser(const std::string& s) : s_(s) {}
    bool parse(JVal& out) {
        skipws();
        out = value();
        skipws();
        return ok_ && pos_ == s_.size();
    }
private:
    const std::string& s_;
    size_t pos_ = 0;
    bool ok_ = true;

    void skipws() {
        while (pos_ < s_.size() && isspace((unsigned char)s_[pos_])) pos_++;
    }

    bool string(std::string& out) {
        if (pos_ >= s_.size() || s_[pos_] != '"') { ok_ = false; return false; }
        pos_++;
        out.clear();
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\' && pos_ < s_.size()) {
                char e = s_[pos_++];
                switch (e) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/': out += '/'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    case 'u':
                        if (pos_ + 4 <= s_.size()) {
                            int cp = (int)std::stoul(s_.substr(pos_, 4), nullptr, 16);
                            pos_ += 4;
                            if (cp < 0x80) out += (char)cp;
                            else if (cp < 0x800) {
                                out += (char)(0xC0 | (cp >> 6));
                                out += (char)(0x80 | (cp & 0x3F));
                            } else {
                                out += (char)(0xE0 | (cp >> 12));
                                out += (char)(0x80 | ((cp >> 6) & 0x3F));
                                out += (char)(0x80 | (cp & 0x3F));
                            }
                        }
                        break;
                    default: out += e;
                }
            } else {
                out += c;
            }
        }
        ok_ = false;
        return false;
    }

    JVal value() {
        JVal v;
        skipws();   // v2.0 FIX: ведущие пробелы — иначе JSON с отступами (не compактный) падал
        if (!ok_ || pos_ >= s_.size()) { ok_ = false; return v; }
        char c = s_[pos_];
        if (c == '{') {
            v.t = JVal::OBJ; pos_++;
            skipws();
            if (pos_ < s_.size() && s_[pos_] == '}') { pos_++; return v; }
            while (ok_) {
                skipws();
                std::string key;
                if (!string(key)) break;
                skipws();
                if (pos_ >= s_.size() || s_[pos_] != ':') { ok_ = false; break; }
                pos_++;
                v.obj.push_back({key, value()});
                skipws();
                if (pos_ < s_.size() && s_[pos_] == ',') { pos_++; continue; }
                if (pos_ < s_.size() && s_[pos_] == '}') { pos_++; break; }
                ok_ = false; break;
            }
            return v;
        }
        if (c == '[') {
            v.t = JVal::ARR; pos_++;
            skipws();
            if (pos_ < s_.size() && s_[pos_] == ']') { pos_++; return v; }
            while (ok_) {
                v.arr.push_back(value());
                skipws();
                if (pos_ < s_.size() && s_[pos_] == ',') { pos_++; continue; }
                if (pos_ < s_.size() && s_[pos_] == ']') { pos_++; break; }
                ok_ = false; break;
            }
            return v;
        }
        if (c == '"') { v.t = JVal::STR; string(v.str); return v; }
        // число / true / false / null
        size_t a = pos_;
        while (pos_ < s_.size() && s_[pos_] != ',' && s_[pos_] != '}' &&
               s_[pos_] != ']' && !isspace((unsigned char)s_[pos_])) pos_++;
        std::string tok = s_.substr(a, pos_ - a);
        if (tok == "null") { v.t = JVal::NUL; return v; }
        if (tok == "true")  { v.t = JVal::NUM; v.num = 1; return v; }
        if (tok == "false") { v.t = JVal::NUM; v.num = 0; return v; }
        try { v.t = JVal::NUM; v.num = std::stod(tok); }
        catch (...) { ok_ = false; }
        return v;
    }
};


} // namespace jsonmini

#endif // JSON_MINI_H
