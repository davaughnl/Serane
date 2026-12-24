// The web tools: what they accept, which addresses run without asking, and reading the service's replies.
#include <iostream>
#include <stdexcept>
#include <string>

#include "web.hpp"

using namespace ax;
using json::Array;
using json::Object;
using json::Value;

static void check(bool ok, const std::string& what) {
  if (!ok) throw std::runtime_error(what);
}

static Value fetch(const std::string& url) { return Value(Object{{"urls", Value(Array{url})}}); }
static Value query(const std::string& q) { return Value(Object{{"query", q}}); }

static void inputs() {
  check(web_problem("web_search", query("std::format")).empty(), "a search");
  for (const Value& bad : {query(""), query("  \n"), query(std::string(2001, 'x')), Value("x"),
                           Value(Object{{"query", "x"}, {"num_results", 0}}), Value(Object{{"query", "x"}, {"num_results", 1.5}}),
                           Value(Object{{"query", "x"}, {"num_results", 11}})})
    check(!web_problem("web_search", bad).empty(), "refused: " + bad.dump().substr(0, 60));
  for (const char* url : {"https://example.com", "http://example.com:8080/a?b=c#d", "HTTPS://Example.com/", "https://8.8.8.8/x",
                          "https://172.32.0.1/", "https://10.example.com/"})
    check(web_problem("web_fetch", fetch(url)).empty(), std::string("a public page: ") + url);
  for (const char* url : {"", "example.com", "file:///etc/passwd", "ftp://example.com/", "https://", "https://localhost/x",
                          "http://LOCALHOST:3000", "http://127.0.0.1/", "http://10.1.2.3/", "http://172.16.0.1/", "http://192.168.1.1/",
                          "http://169.254.169.254/latest/meta-data", "http://[::1]/", "http://printer/", "http://nas.local/",
                          "http://db.internal./x", "https://user:pw@example.com/", "https://example.com/a b", "https://example.com/\n"})
    check(!web_problem("web_fetch", fetch(url)).empty(), std::string("refused: ") + url);
  check(web_problem("web_fetch", Value(Object{{"urls", "https://example.com"}})).empty(), "one address as a string");
  check(!web_problem("web_fetch", Value(Object{{"urls", Value(Array{})}})).empty(), "no addresses");
  Array many;
  for (int i = 0; i < 6; ++i) many.push_back("https://example.com/" + std::to_string(i));
  check(!web_problem("web_fetch", Value(Object{{"urls", Value(std::move(many))}})).empty(), "too many addresses");
}

static void links() {
  WebLinks links;
  links.learn("Title: A\nURL: https://a.com/docs/\nSee [it](https://b.com/x), https://c.com/y. and https://en.wikipedia.org/wiki/Foo_(bar)\n"
              "\"https://d.com/q?a=1\" http https:/ https://e.com/#part");
  for (const char* url : {"https://a.com/docs", "https://a.com/docs/", "https://b.com/x", "https://c.com/y", "https://c.com/y#frag",
                          "https://en.wikipedia.org/wiki/Foo_(bar)", "https://d.com/q?a=1", "https://e.com"})
    check(links.knows(url), std::string("known: ") + url);
  for (const char* url : {"https://a.com", "https://a.com/docs?secret=1", "https://a.com/docs/more", "https://d.com/q?a=12",
                          "http://a.com/docs", "https://evil.com/"})
    check(!links.knows(url), std::string("not known: ") + url);
  check(!links.knows_all(Value(Object{{"urls", Value(Array{"https://b.com/x", "https://evil.com/?k=v"})}})), "every address has to be known");
}

static void replies() {
  const std::string ok = R"({"jsonrpc":"2.0","id":1,"result":{"content":[{"type":"text","text":"a"},{"type":"text","text":"b"}]}})";
  for (const std::string& body : {ok, "event: message\ndata: " + ok + "\n\n", "data: " + ok, ": ping\r\n\r\ndata: " + ok + "\r\n\r\n"}) {
    const ToolResult r = parse_web_reply(body);
    check(!r.is_error && r.text == "a\n\nb", "a reply: " + body.substr(0, 20));
  }
  const ToolResult bad = parse_web_reply(R"({"result":{"isError":true,"content":[{"type":"text","text":"no"}]}})");
  check(bad.is_error && bad.text == "no", "a failed call");
  check(parse_web_reply(R"({"error":{"code":-1,"message":"nope"}})").text.find("nope") != std::string::npos, "a protocol error");
  for (const char* body : {"", "<html>", "[]", "data: {}\n\n"}) check(parse_web_reply(body).is_error, std::string("unreadable: ") + body);
}

int main() {
  try {
    inputs();
    links();
    replies();
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << "\n";
    return 1;
  }
  std::cout << "web tests passed\n";
}
