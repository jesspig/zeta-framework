#include <algorithm>
#include <cctype>
#include <regex>
#include <set>
#include <stdexcept>

#include "sha256.hpp"
#include "zeta/framework/hmr.hpp"

namespace zeta::framework {

std::string digest_text(const HmrFile& input) {
  if (auto text = std::get_if<std::string>(&input))
    return detail::sha256_hex(*text);
  const auto& bytes = std::get<HmrBytes>(input);
  return detail::sha256_hex(std::string(bytes.begin(), bytes.end()));
}

FileSignature sign_file(const std::string& path, const HmrReader& read) {
  auto content = read(path);
  if (!content) throw std::runtime_error("HMR_FILE_MISSING: " + path);
  return {path, digest_text(*content)};
}

std::string normalize_path(std::string path) {
  std::replace(path.begin(), path.end(), '\\', '/');
  bool rooted = path.starts_with("/");
  bool absolute =
      rooted ||
      (path.size() >= 3 && std::isalpha(static_cast<unsigned char>(path[0])) &&
       path.substr(1, 2) == ":/");
  HmrPaths parts;
  for (std::size_t start = 0; start < path.size();) {
    auto end = path.find('/', start);
    auto part = path.substr(start, end - start);
    if (part == "..") {
      if (!parts.empty() && parts.back() != "..")
        parts.pop_back();
      else if (!absolute)
        parts.push_back(part);
    } else if (!part.empty() && part != ".")
      parts.push_back(part);
    if (end == std::string::npos) break;
    start = end + 1;
  }
  std::string out;
  for (auto& part : parts) {
    if (!out.empty()) out += "/";
    out += part;
  }
  return rooted ? "/" + out : out;
}

HmrPaths parse_imports(const std::string& source, const std::string& file) {
  static const std::regex pattern(
      R"rx((?:import|export)\s+(?:[\s\S]*?\s+from\s*)?["']([^"']+)["']|import\s*\(\s*["']([^"']+)["']\s*\))rx");
  std::set<std::string> found;
  auto path = normalize_path(file);
  auto slash = path.rfind('/');
  auto dir =
      slash == std::string::npos || !slash ? "" : path.substr(0, slash + 1);
  for (std::sregex_iterator it(source.begin(), source.end(), pattern), end;
       it != end; ++it) {
    auto specifier = (*it)[1].matched ? (*it)[1].str() : (*it)[2].str();
    if (specifier.starts_with("."))
      found.insert(normalize_path(dir + specifier));
  }
  return {found.begin(), found.end()};
}

ImportGraph build_import_graph(HmrPaths entries, const HmrReader& read) {
  ImportGraph graph;
  for (std::size_t i = 0; i < entries.size(); ++i) {
    auto file = normalize_path(entries[i]);
    if (graph.edges.contains(file)) continue;
    auto& edges = graph.edges[file];
    auto text = read(file);
    if (!text || !std::holds_alternative<std::string>(*text)) continue;
    for (auto& spec : parse_imports(std::get<std::string>(*text), file)) {
      for (auto suffix : {"", ".ts", ".tsx", ".js", ".mjs", "/index.ts"}) {
        if (!read(spec + suffix)) continue;
        edges.push_back(normalize_path(spec + suffix));
        entries.push_back(edges.back());
        break;
      }
    }
    std::sort(edges.begin(), edges.end());
  }
  for (auto& [file, edges] : graph.edges) graph.nodes.push_back(file);
  return graph;
}

std::vector<HmrPaths> detect_cycles(const ImportGraph& graph) {
  std::map<std::string, int> state;
  HmrPaths stack;
  std::vector<HmrPaths> cycles;
  std::function<void(const std::string&)> visit = [&](const std::string& node) {
    if (state[node] == 1) {
      cycles.emplace_back(std::find(stack.begin(), stack.end(), node),
                          stack.end());
      cycles.back().push_back(node);
    }
    if (state[node]) return;
    state[node] = 1;
    stack.push_back(node);
    if (graph.edges.contains(node))
      for (auto& next : graph.edges.at(node)) visit(next);
    stack.pop_back();
    state[node] = 2;
  };
  for (auto& node : graph.nodes) visit(node);
  return cycles;
}

HmrPaths closure_of(const ImportGraph& graph, const std::string& entry) {
  std::set<std::string> seen;
  HmrPaths queue{normalize_path(entry)};
  for (std::size_t i = 0; i < queue.size(); ++i) {
    if (!seen.insert(queue[i]).second || !graph.edges.contains(queue[i]))
      continue;
    auto& edges = graph.edges.at(queue[i]);
    queue.insert(queue.end(), edges.begin(), edges.end());
  }
  return {seen.begin(), seen.end()};
}

std::string closure_digest(const ImportGraph& graph, const std::string& entry,
                           const HmrSignatures& signatures) {
  std::string parts;
  for (auto& file : closure_of(graph, entry)) {
    if (!parts.empty()) parts += char(1);
    parts +=
        file + char(0) +
        (signatures.contains(file) ? signatures.at(file) : digest_text(file));
  }
  return digest_text(parts);
}

GraphAnalysis analyze_graph(const ImportGraph& graph, HmrPaths changed,
                            const HmrPaths& entries, const HmrPaths& accepts) {
  GraphAnalysis result;
  result.cycles = detect_cycles(graph);
  std::set<std::string> boundaries, accepted, declined;
  for (auto& file : accepts) boundaries.insert(normalize_path(file));
  std::map<std::string, HmrPaths> parents;
  for (auto& [file, edges] : graph.edges)
    for (auto& edge : edges) parents[edge].push_back(file);
  for (std::size_t i = 0; i < changed.size(); ++i) {
    auto file = normalize_path(changed[i]);
    if (boundaries.contains(file))
      accepted.insert(file);
    else if (declined.insert(file).second) {
      auto& next = parents[file];
      changed.insert(changed.end(), next.begin(), next.end());
    }
  }
  result.accepted.assign(accepted.begin(), accepted.end());
  result.declined.assign(declined.begin(), declined.end());
  // Only declined paths connect entries. Union their first owners transitively.
  std::map<std::string, std::string> owner, parent;
  auto root = [&](std::string path) {
    while (parent.contains(path)) path = parent.at(path);
    return path;
  };
  HmrPaths affected;
  std::set<std::string> seen;
  for (auto& raw : entries) {
    auto entry = normalize_path(raw);
    for (auto& file : closure_of(graph, entry)) {
      if (!declined.contains(file)) continue;
      if (seen.insert(entry).second) affected.push_back(entry);
      auto [it, added] = owner.emplace(file, entry);
      auto left = root(it->second), right = root(entry);
      if (!added && left != right) parent[right] = left;
    }
  }
  std::map<std::string, std::size_t> index;
  for (auto& entry : affected) {
    auto [it, added] = index.emplace(root(entry), index.size());
    if (added) result.partitions.emplace_back();
    result.partitions[it->second].push_back(entry);
  }
  for (auto& group : result.partitions) std::sort(group.begin(), group.end());
  return result;
}

}  // namespace zeta::framework
