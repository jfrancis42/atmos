// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// atmos/json.hpp — a deliberately small JSON reader/writer for the atmos server protocol (registration,
// welcome, status messages) and for the NOAA SWPC space-weather files. std-only, no dependencies.
//
// It parses RFC 8259 JSON into a tree of Json values (null, bool, number, string, array, object). Not
// supported: \u escapes outside the BMP are passed through as two UTF-8-encoded surrogates (harmless for
// this protocol, which is ASCII in practice). Numbers are doubles. Object keys keep insertion order.
#pragma once
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace atmos {

struct Json {
	enum Type { Null, Bool, Number, String, Array, Object };
	Type type = Null;
	bool b = false;
	double num = 0;
	std::string str;
	std::vector<Json> arr;
	std::vector<std::pair<std::string, Json>> obj;

	Json() = default;
	Json(bool v) : type(Bool), b(v) {}
	Json(int v) : type(Number), num(v) {}
	Json(long v) : type(Number), num(double(v)) {}
	Json(long long v) : type(Number), num(double(v)) {}
	Json(unsigned long v) : type(Number), num(double(v)) {}
	Json(unsigned long long v) : type(Number), num(double(v)) {}
	Json(double v) : type(Number), num(v) {}
	Json(const char *s) : type(String), str(s) {}
	Json(const std::string &s) : type(String), str(s) {}
	static Json array() { Json j; j.type = Array; return j; }
	static Json object() { Json j; j.type = Object; return j; }

	bool is_null() const { return type == Null; }
	bool is_num() const { return type == Number; }
	bool is_str() const { return type == String; }
	bool is_obj() const { return type == Object; }
	bool is_arr() const { return type == Array; }

	// object access; a missing key reads as a shared null
	const Json &operator[](const std::string &k) const {
		static const Json nul;
		if (type != Object) return nul;
		for (auto &kv : obj) if (kv.first == k) return kv.second;
		return nul;
	}
	bool has(const std::string &k) const { if (type != Object) return false; for (auto &kv : obj) if (kv.first == k) return true; return false; }
	Json &set(const std::string &k, const Json &v) {
		if (type != Object) { type = Object; obj.clear(); }
		for (auto &kv : obj) if (kv.first == k) { kv.second = v; return *this; }
		obj.emplace_back(k, v);
		return *this;
	}
	Json &push(const Json &v) { if (type != Array) { type = Array; arr.clear(); } arr.push_back(v); return *this; }
	size_t size() const { return type == Array ? arr.size() : type == Object ? obj.size() : 0; }
	const Json &at(size_t i) const { static const Json nul; return (type == Array && i < arr.size()) ? arr[i] : nul; }

	double number_or(double d) const { return type == Number ? num : d; }
	std::string string_or(const std::string &d) const { return type == String ? str : d; }
	bool bool_or(bool d) const { return type == Bool ? b : d; }

	// ---- writer
	std::string dump() const { std::string o; write(o); return o; }
	void write(std::string &o) const {
		switch (type) {
			case Null: o += "null"; break;
			case Bool: o += b ? "true" : "false"; break;
			case Number: {
				if (!std::isfinite(num)) { o += "null"; break; }
				char buf[40];
				if (num == std::floor(num) && std::fabs(num) < 1e15) std::snprintf(buf, sizeof buf, "%.0f", num);
				else std::snprintf(buf, sizeof buf, "%.10g", num);
				o += buf; break;
			}
			case String: quote(o, str); break;
			case Array: { o += '['; for (size_t i = 0; i < arr.size(); i++) { if (i) o += ','; arr[i].write(o); } o += ']'; break; }
			case Object: { o += '{'; for (size_t i = 0; i < obj.size(); i++) { if (i) o += ','; quote(o, obj[i].first); o += ':'; obj[i].second.write(o); } o += '}'; break; }
		}
	}
	static void quote(std::string &o, const std::string &s) {
		o += '"';
		for (unsigned char c : s) {
			switch (c) {
				case '"': o += "\\\""; break;
				case '\\': o += "\\\\"; break;
				case '\n': o += "\\n"; break;
				case '\r': o += "\\r"; break;
				case '\t': o += "\\t"; break;
				default:
					if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); o += b; }
					else o += char(c);
			}
		}
		o += '"';
	}

	// ---- reader (throws std::runtime_error on malformed input)
	static Json parse(const std::string &s) {
		size_t i = 0;
		Json j = parse_value(s, i, 0);
		skip_ws(s, i);
		if (i != s.size()) throw std::runtime_error("json: trailing characters");
		return j;
	}

private:
	static void skip_ws(const std::string &s, size_t &i) { while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) i++; }
	static void expect(const std::string &s, size_t &i, const char *lit) {
		for (const char *p = lit; *p; p++, i++) if (i >= s.size() || s[i] != *p) throw std::runtime_error("json: bad literal");
	}
	static void put_utf8(std::string &o, unsigned cp) {
		if (cp < 0x80) o += char(cp);
		else if (cp < 0x800) { o += char(0xC0 | (cp >> 6)); o += char(0x80 | (cp & 0x3F)); }
		else { o += char(0xE0 | (cp >> 12)); o += char(0x80 | ((cp >> 6) & 0x3F)); o += char(0x80 | (cp & 0x3F)); }
	}
	static std::string parse_string(const std::string &s, size_t &i) {
		if (s[i] != '"') throw std::runtime_error("json: expected string");
		i++;
		std::string o;
		while (true) {
			if (i >= s.size()) throw std::runtime_error("json: unterminated string");
			char c = s[i++];
			if (c == '"') break;
			if (c != '\\') { o += c; continue; }
			if (i >= s.size()) throw std::runtime_error("json: bad escape");
			char e = s[i++];
			switch (e) {
				case '"': o += '"'; break; case '\\': o += '\\'; break; case '/': o += '/'; break;
				case 'b': o += '\b'; break; case 'f': o += '\f'; break; case 'n': o += '\n'; break;
				case 'r': o += '\r'; break; case 't': o += '\t'; break;
				case 'u': {
					if (i + 4 > s.size()) throw std::runtime_error("json: bad \\u");
					unsigned cp = unsigned(std::strtoul(s.substr(i, 4).c_str(), nullptr, 16));
					i += 4; put_utf8(o, cp); break;
				}
				default: throw std::runtime_error("json: bad escape");
			}
		}
		return o;
	}
	static Json parse_value(const std::string &s, size_t &i, int depth) {
		if (depth > 64) throw std::runtime_error("json: too deep");
		skip_ws(s, i);
		if (i >= s.size()) throw std::runtime_error("json: unexpected end");
		const char c = s[i];
		if (c == '{') {
			Json j = object(); i++;
			skip_ws(s, i);
			if (i < s.size() && s[i] == '}') { i++; return j; }
			while (true) {
				skip_ws(s, i);
				if (i >= s.size()) throw std::runtime_error("json: unexpected end");
				std::string k = parse_string(s, i);
				skip_ws(s, i);
				if (i >= s.size() || s[i] != ':') throw std::runtime_error("json: expected ':'");
				i++;
				j.obj.emplace_back(std::move(k), parse_value(s, i, depth + 1));
				skip_ws(s, i);
				if (i < s.size() && s[i] == ',') { i++; continue; }
				if (i < s.size() && s[i] == '}') { i++; return j; }
				throw std::runtime_error("json: expected ',' or '}'");
			}
		}
		if (c == '[') {
			Json j = array(); i++;
			skip_ws(s, i);
			if (i < s.size() && s[i] == ']') { i++; return j; }
			while (true) {
				j.arr.push_back(parse_value(s, i, depth + 1));
				skip_ws(s, i);
				if (i < s.size() && s[i] == ',') { i++; continue; }
				if (i < s.size() && s[i] == ']') { i++; return j; }
				throw std::runtime_error("json: expected ',' or ']'");
			}
		}
		if (c == '"') return Json(parse_string(s, i));
		if (c == 't') { expect(s, i, "true"); return Json(true); }
		if (c == 'f') { expect(s, i, "false"); return Json(false); }
		if (c == 'n') { expect(s, i, "null"); return Json(); }
		// number: the JSON grammar only (-?(0|[1-9]d*)(.d+)?([eE][+-]?d+)?), never NaN, Infinity or hex,
		// which strtod would also accept; and the value must be finite (1e400 is refused, not infinity)
		size_t k = i;
		auto dig = [&](size_t at) { return at < s.size() && s[at] >= '0' && s[at] <= '9'; };
		if (k < s.size() && s[k] == '-') k++;
		if (!dig(k)) throw std::runtime_error("json: bad value");
		if (s[k] == '0') k++; else while (dig(k)) k++;
		if (k < s.size() && s[k] == '.') { k++; if (!dig(k)) throw std::runtime_error("json: bad number"); while (dig(k)) k++; }
		if (k < s.size() && (s[k] == 'e' || s[k] == 'E')) {
			k++;
			if (k < s.size() && (s[k] == '+' || s[k] == '-')) k++;
			if (!dig(k)) throw std::runtime_error("json: bad number");
			while (dig(k)) k++;
		}
		const std::string tok = s.substr(i, k - i);
		const double v = std::strtod(tok.c_str(), nullptr);
		if (!std::isfinite(v)) throw std::runtime_error("json: number out of range");
		i = k;
		return Json(v);
	}
};

}  // namespace atmos
