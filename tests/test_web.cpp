// The web tools: what they accept, which addresses run without asking, and reading the service's replies.
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

#include "web.hpp"

using namespace ax;
using json::Array;
using json::Object;
using json::Value;

namespace {

void check(bool ok, const std::string& what) {
  if (!ok) throw std::runtime_error(what);
}

bool searchable(const Value& input) { return web_problem("web_search", input).empty(); }
bool fetchable(Value urls) { return web_problem("web_fetch", Value(Object{{"urls", std::move(urls)}})).empty(); }
Value query(const std::string& q) { return Value(Object{{"query", q}}); }
Value wanting(Value results) { return Value(Object{{"query", "x"}, {"num_results", std::move(results)}}); }

void searches() {
  check(searchable(query("std::format")), "a search");
  for (const Value& bad : {query(""), query("  \n"), query(std::string(2001, 'x')), Value("x"), wanting(Value(0)),
                           wanting(Value(1.5)), wanting(Value(11))})
    check(!searchable(bad), "refused: " + bad.dump().substr(0, 60));
}

void public_addresses() {
  for (const char* url : {"https://example.com", "http://example.com:8080/a?b=c#d", "HTTPS://Example.com/", "https://8.8.8.8/x",
                          "https://172.32.0.1/", "https://10.example.com/"})
    check(fetchable(Value(Array{url})), std::string("a public page: ") + url);
}

void refused(std::initializer_list<const char*> urls) {
  for (const char* url : urls) check(!fetchable(Value(Array{url})), std::string("refused: ") + url);
}

void private_addresses() {
  // Not a web page at all.
  refused({"", "example.com", "file:///etc/passwd", "ftp://example.com/", "https://"});
  // This machine.
  refused({"https://localhost/x", "http://LOCALHOST:3000", "http://127.0.0.1/", "http://[::1]/"});
  // The network around it.
  refused({"http://10.1.2.3/", "http://172.16.0.1/", "http://192.168.1.1/", "http://169.254.169.254/latest/meta-data",
           "http://printer/", "http://nas.local/", "http://db.internal./x"});
  // Credentials and stray whitespace.
  refused({"https://user:pw@example.com/", "https://example.com/a b", "https://example.com/\n"});
}

void address_lists() {
  check(fetchable(Value("https://example.com")), "one address as a string");
  check(!fetchable(Value(Array{})), "no addresses");
  Array many;
  for (int i = 0; i < 6; ++i) many.push_back("https://example.com/" + std::to_string(i));
  check(!fetchable(Value(std::move(many))), "too many addresses");
}

void links() {
  WebLinks seen;
  seen.learn("Title: A\nURL: https://a.com/docs/\nSee [it](https://b.com/x), https://c.com/y. and https://en.wikipedia.org/wiki/Foo_(bar)\n"
             "\"https://d.com/q?a=1\" http https:/ https://e.com/#part");
  const auto expect_known = [&](bool known, std::initializer_list<const char*> urls) {
    for (const char* url : urls) check(seen.knows(url) == known, std::string(known ? "known: " : "not known: ") + url);
  };
  expect_known(true, {"https://a.com/docs", "https://a.com/docs/", "https://b.com/x", "https://c.com/y", "https://c.com/y#frag",
                      "https://en.wikipedia.org/wiki/Foo_(bar)", "https://d.com/q?a=1", "https://e.com"});
  expect_known(false, {"https://a.com", "https://a.com/docs?secret=1", "https://a.com/docs/more", "https://d.com/q?a=12",
                       "http://a.com/docs", "https://evil.com/"});
  const Value mixed(Object{{"urls", Value(Array{"https://b.com/x", "https://evil.com/?k=v"})}});
  check(!seen.knows_all(mixed), "every address has to be known");
}

// The same answer as plain JSON and in each event-stream framing.
void good_replies() {
  const std::string json = R"({"jsonrpc":"2.0","id":1,"result":{"content":[{"type":"text","text":"a"},{"type":"text","text":"b"}]}})";
  const std::pair<std::string, std::string> framings[] = {
      {"", ""}, {"event: message\ndata: ", "\n\n"}, {"data: ", ""}, {": ping\r\n\r\ndata: ", "\r\n\r\n"}};
  for (const auto& [before, after] : framings) {
    const std::string body = before + json + after;
    const ToolResult reply = parse_web_reply(body);
    check(!reply.is_error && reply.text == "a\n\nb", "a reply: " + body.substr(0, 20));
  }
}

void bad_replies() {
  const ToolResult failed = parse_web_reply(R"({"result":{"isError":true,"content":[{"type":"text","text":"no"}]}})");
  check(failed.is_error && failed.text == "no", "a failed call");
  const std::string protocol = parse_web_reply(R"({"error":{"code":-1,"message":"nope"}})").text;
  check(protocol.find("nope") != std::string::npos, "a protocol error");
  for (const char* body : {"", "<html>", "[]", "data: {}\n\n"})
    check(parse_web_reply(body).is_error, std::string("unreadable: ") + body);
}

}  // namespace

int main() {
  try {
    for (auto* test : {searches, public_addresses, private_addresses, address_lists, links, good_replies, bad_replies}) test();
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << "\n";
    return 1;
  }
  std::cout << "web tests passed\n";
}
