#include "ops/publish.h"

#include <stdexcept>

#include "ops/import_render.h"

#include "core/diagnostics.h"
#include <algorithm>
#include <sstream>
#include "ops/build.h"
namespace hs {

std::string normalize_git_ignore(const std::string& in) {
  std::string p = trim(in);
  for (char& c : p)
    if (c == '\\') c = '/';
  while (starts_with(p, "./")) p = p.substr(2);
  while (!p.empty() && p.front() == '/') p.erase(0, 1);
  while (!p.empty() && p.back() == '/') p.pop_back();
  if (p.empty()) throw std::runtime_error("a git-ignore rule needs a path or pattern, e.g. secrets/ or *.env");
  return p;
}

bool git_ignore_matches(const std::string& p, const std::string& path) {
  if (glob_match(p, path) || glob_match(p + "/**", path)) return true;
  // No slash: a name at any depth, as in .gitignore.
  return p.find('/') == std::string::npos && (glob_match("**/" + p, path) || glob_match("**/" + p + "/**", path));
}

bool git_ignored(const Namespace& ns, const std::string& path) {
  for (auto& [p, why] : ns.git_ignore)
    if (git_ignore_matches(p, path)) return true;
  return false;
}

static nlohmann::json rule_json(const Namespace& ns, const std::string& p, const std::string& why) {
  nlohmann::json files = nlohmann::json::array();
  for (auto& [path, e] : ns.files)
    if (git_ignore_matches(p, path)) files.push_back(path);
  return {{"pattern", p}, {"reason", why}, {"files", files}};
}

nlohmann::json git_ignore_list(Repo& repo) {
  Namespace ns = repo.work_ns();
  nlohmann::json out = nlohmann::json::array();
  for (auto& [p, why] : ns.git_ignore) out.push_back(rule_json(ns, p, why));
  return out;
}

nlohmann::json git_ignore_add(Repo& repo, const std::string& pattern, const std::string& reason) {
  if (trim(reason).empty())
    throw std::runtime_error("say why it stays out of git (--reason), so other agents know");
  std::string p = normalize_git_ignore(pattern);
  Namespace ns = repo.work_ns();
  ns.git_ignore[p] = trim(reason);
  repo.set_work_ns(ns, "git-ignore", "git-ignore " + p);
  return rule_json(ns, p, trim(reason));
}

void git_ignore_remove(Repo& repo, const std::string& pattern) {
  std::string p = normalize_git_ignore(pattern);
  Namespace ns = repo.work_ns();
  if (!ns.git_ignore.erase(p)) throw std::runtime_error("no git-ignore rule " + p);
  repo.set_work_ns(ns, "git-ignore", "stop git-ignoring " + p);
}

bool publish_on_push(const Repo& repo) {
  return repo.config().publish_on_push && !repo.config().publish_git_dir.empty();
}

static RunResult git(const fs::path& dir, const std::string& args) {
  // Commit the rendered bytes exactly; never let a global autocrlf rewrite them.
  return run_command(dir, "git -c core.autocrlf=false -c core.safecrlf=false " + args);
}

static void must(const RunResult& r, const std::string& what) {
  if (r.code != 0) throw std::runtime_error(what + " failed: " + trim(r.output));
}

nlohmann::json publish(Repo& repo, const std::string& branch_in) {
  OperationLog audit(repo.hs_dir()/"logs","publish",{{"agent",repo.agent()}});
  const Config& c=repo.config();
  if(c.publish_git_dir.empty())throw std::runtime_error("no [publish] git_dir in .hs/config.toml");
  std::string branch=branch_in.empty()?repo.branch():branch_in;
  Store& s=repo.store();
  auto head=s.ref("branch/"+branch);
  if(!head||head->empty())throw std::runtime_error("branch "+branch+" has no commits");
  Hash ns=load_commit(s,*head).ns;
  Namespace tree=load_namespace(s,ns);
  audit.annotate({{"commit",*head},{"namespace",ns}});
  fs::path dir=from_utf8(c.publish_git_dir);
  if(dir.is_relative())dir=repo.root()/dir;
  dir=fs::absolute(dir).lexically_normal();
  if(dir==fs::absolute(repo.root()).lexically_normal())
    throw std::runtime_error("publish.git_dir must be a dedicated generated working copy");
  bool url=c.publish_remote.find("://")!=std::string::npos||c.publish_remote.find('@')!=std::string::npos||
           (!c.publish_remote.empty()&&fs::exists(from_utf8(c.publish_remote)));
  std::string remote=url?"origin":c.publish_remote;
  if(!fs::exists(dir/".git")) {
    fs::create_directories(dir);
    if(url)must(git(dir.parent_path(),"clone "+shell_quote(c.publish_remote)+" "+shell_quote(dir.string())),"git clone");
    else must(git(dir,"init -q"),"git init");
  }
  std::vector<std::string> branches{c.publish_branch};
  for(auto& b:c.publish_alias_branches)
    if(std::find(branches.begin(),branches.end(),b)==branches.end())branches.push_back(b);
  for(auto& b:branches)must(git(dir,"check-ref-format "+shell_quote("refs/heads/"+b)),"validate publish branch");
  // Nothing to publish: this head is the one last published, the working copy
  // is at its commit, and every destination has that commit on every branch.
  // Asking the destinations is a few small requests; nothing is fetched,
  // rendered, read or hashed. Anything else (a destination that lacks it or
  // cannot be asked, a working copy somewhere else) takes the full route below.
  if(s.ref("publish/"+branch).value_or("")==*head) {
    auto tip=git(dir,"log -1 --format=%s"),at=git(dir,"rev-parse HEAD");
    std::string commit_id=trim(at.output);
    bool same=tip.code==0&&at.code==0&&!commit_id.empty()&&
              trim(tip.output).rfind("hashstash publish #"+short_hash(*head)+" ",0)==0;
    std::vector<std::pair<std::string,std::string>> ask;
    if(!remote.empty())ask.emplace_back("primary",remote);
    if(!c.publish_mirror_remote.empty())ask.emplace_back("mirror",c.publish_mirror_remote);
    nlohmann::json have=nlohmann::json::array();
    for(auto& [label,destination]:ask) {
      for(auto& b:branches) {
        if(!same)break;
        auto r=git(dir,"ls-remote --heads "+shell_quote(destination)+" "+shell_quote("refs/heads/"+b));
        std::istringstream in(r.output);std::string h;in>>h;
        same=r.code==0&&h==commit_id;
      }
      if(same)have.push_back({{"destination",label},{"branches",branches},{"git_commit",commit_id},{"verified",true}});
    }
    if(same) {
      audit.annotate({{"skipped","already published"},{"destinations",have.size()}});
      nlohmann::json out={{"commit",short_hash(*head)},{"dir",to_generic(dir)},{"written",0},{"deleted",0},
        {"changed",false},{"skipped","already published: the head and every destination are as the last publish left them"},
        {"destinations",have},{"parity_verified",!ask.empty()}};
      if(!remote.empty())out["pushed"]=remote+"/"+c.publish_branch;
      return out;
    }
  }
  if(!remote.empty())must(git(dir,"fetch -q "+shell_quote(remote)),"git fetch");
  std::string tracking=remote+"/"+c.publish_branch;
  if(!remote.empty()&&git(dir,"rev-parse --verify -q "+shell_quote(tracking)).code==0)
    must(git(dir,"checkout -q -B "+shell_quote(c.publish_branch)+" "+shell_quote(tracking)),"git checkout");
  else must(git(dir,"checkout -q -B "+shell_quote(c.publish_branch)),"git checkout");

  RenderResult rr=render_to(repo,dir,ns,[&](const std::string& path){return git_ignored(tree,path);});
  // The namespace, including its explicit git-ignore rules, is the manifest.
  // Stage raw bytes: global .gitignore, autocrlf and clean filters must not drop
  // stored files or silently transform their contents.
  std::vector<std::string> paths;
  std::string input_paths;
  for(auto& [path,e]:tree.files) {
    if(git_ignored(tree,path))continue;
    fs::path rel=from_utf8(path);
    if(rel.is_absolute()||path.find('\\')!=std::string::npos)
      throw std::runtime_error("unsafe export path");
    for(auto& part:rel)if(part==".."||part==".git"||part==".hs")
      throw std::runtime_error("unsafe export path");
    if(read_file(dir/rel)!=render_entry(s,e))
      throw std::runtime_error("export differs from stored bytes: "+path);
    paths.push_back(path);
    input_paths+=nlohmann::json(to_generic(dir/rel)).dump()+"\n";
  }
  std::map<std::string,std::string> modes;
  auto old_index=git(dir,"ls-files --stage -z");
  must(old_index,"read git index");
  for(size_t p=0;p<old_index.output.size();) {
    size_t end=old_index.output.find('\0',p),tab=old_index.output.find('\t',p);
    if(end==std::string::npos||tab==std::string::npos||tab>end)break;
    std::string mode=old_index.output.substr(p,6);
    modes[old_index.output.substr(tab+1,end-tab-1)]=mode=="100755"?mode:"100644";
    p=end+1;
  }
  fs::path metadata=repo.hs_dir()/"publish";
  fs::create_directories(metadata);
  write_file(metadata/"paths.txt",input_paths);
  auto objects=git(dir,"hash-object -w --no-filters --stdin-paths < "+shell_quote((metadata/"paths.txt").string()));
  must(objects,"hash exported source");
  std::istringstream hashes(objects.output);
  std::string index,oid;
  for(auto& path:paths) {
    if(!(hashes>>oid))throw std::runtime_error("incomplete export object manifest");
    index+=(modes.count(path)?modes[path]:"100644")+" "+oid+"\t"+path;
    index.push_back('\0');
  }
  if(hashes>>oid)throw std::runtime_error("unexpected export object");
  write_file(metadata/"index.bin",index);
  must(git(dir,"read-tree --empty"),"clear generated index");
  must(git(dir,"update-index -z --index-info < "+shell_quote((metadata/"index.bin").string())),"stage generated manifest");
  auto tree_result=git(dir,"write-tree");must(tree_result,"verify source tree");
  std::string git_tree=trim(tree_result.output);
  bool changed=git(dir,"diff --cached --quiet").code!=0;
  std::string last=s.ref("publish/"+branch).value_or(""),body;
  int count=0;
  for(auto h=*head;!h.empty()&&h!=last&&count<50;) {
    Commit cm=load_commit(s,h);
    body+="- "+cm.message+" (#"+short_hash(h)+")\n";++count;
    h=cm.parents.empty()?"":cm.parents[0];
  }
  std::string message="hashstash publish #"+short_hash(*head)+" ("+branch+")\n\n"+body;
  write_file(metadata/"message.txt",message);
  std::string tip=trim(git(dir,"log -1 --format=%s").output);
  bool record=changed||tip.rfind("hashstash publish #"+short_hash(*head)+" ",0)!=0;
  nlohmann::json out={{"commit",short_hash(*head)},{"dir",to_generic(dir)},{"written",rr.written},
    {"deleted",rr.deleted},{"git_ignored",rr.ignored},{"changed",changed},{"files",paths.size()},{"tree",git_tree}};
  if(record) {
    must(git(dir,"-c user.name=hashstash -c user.email=hashstash@localhost commit -q "+
      std::string(changed?"":"--allow-empty ")+"-F "+shell_quote((metadata/"message.txt").string())),"git commit");
    out["git_commit"]=trim(git(dir,"rev-parse --short HEAD").output);
  }
  auto committed_tree=git(dir,"rev-parse "+shell_quote("HEAD^{tree}"));must(committed_tree,"verify committed source tree");
  if(trim(committed_tree.output)!=git_tree)throw std::runtime_error("commit hooks changed the verified source tree");
  std::string commit_id=trim(git(dir,"rev-parse HEAD").output);
  std::vector<std::pair<std::string,std::string>> destinations;
  if(!remote.empty())destinations.emplace_back("primary",remote);
  if(!c.publish_mirror_remote.empty())destinations.emplace_back("mirror",c.publish_mirror_remote);
  auto remote_head=[&](const std::string& destination,const std::string& b) {
    auto r=git(dir,"ls-remote --heads "+shell_quote(destination)+" "+shell_quote("refs/heads/"+b));
    must(r,"read publication destination");
    std::istringstream in(r.output);std::string h;in>>h;return h;
  };
  // Refuse divergent destinations before pushing either repository. Never
  // force-push a manually changed mirror or compatibility branch.
  for(auto& [label,destination]:destinations)for(auto& b:branches) {
    std::string h=remote_head(destination,b);
    if(h.empty()||h==commit_id)continue;
    must(git(dir,"fetch -q --no-tags "+shell_quote(destination)+" "+shell_quote("refs/heads/"+b)),"fetch publication destination");
    if(git(dir,"merge-base --is-ancestor "+shell_quote(h)+" "+shell_quote(commit_id)).code!=0)
      throw std::runtime_error(label+"/"+b+" has diverged; reconcile it before publishing");
  }
  nlohmann::json published=nlohmann::json::array();
  try {
    for(auto& [label,destination]:destinations) {
      OperationLog target({}, "publish.destination",{{"destination",label},{"tree",git_tree}});
      std::string refs;
      for(auto& b:branches)refs+=" "+shell_quote("HEAD:refs/heads/"+b);
      must(git(dir,"push -q --atomic "+shell_quote(destination)+refs),"push "+label);
      for(auto& b:branches)if(remote_head(destination,b)!=commit_id)
        throw std::runtime_error(label+"/"+b+" changed during publication");
      published.push_back({{"destination",label},{"branches",branches},{"git_commit",commit_id},
                           {"tree",git_tree},{"verified",true}});
    }
  } catch(std::exception& e) {
    audit.error(e.what());
    audit.annotate({{"completed_destinations",published.size()}});
    throw std::runtime_error("publication incomplete ("+std::to_string(published.size())+"/"+
      std::to_string(destinations.size())+" destinations verified): "+e.what()+". Retry publish after resolving the error.");
  }
  out["destinations"]=published;
  out["parity_verified"]=!destinations.empty();
  if(!remote.empty())out["pushed"]=remote+"/"+c.publish_branch;
  audit.annotate({{"files",paths.size()},{"tree",git_tree},{"destinations",published.size()},{"parity_verified",!destinations.empty()}});
  s.set_ref("publish/"+branch,*head);
  repo.record("publish",ns,*head,"verified source export: "+git_tree);
  return out;
}

}  // namespace hs
