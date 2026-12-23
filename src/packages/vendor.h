#pragma once

#include "packages/resolver.h"

namespace azora::Vendor {

void create(const std::string& root, const Lockfile& lock, const std::vector<PackageResolver::Resolution>& members);
void verify(const std::string& root, const Lockfile& lock);
void checkSources(const std::string& dir, const Manifest& manifest);
std::string location(const std::string& root, const std::string& name);
const Lockfile::Locked& match(const std::string& root, const Lockfile& lock,
                              const Manifest& from, const Manifest::Dependency& dependency);

}  // namespace azora::Vendor
