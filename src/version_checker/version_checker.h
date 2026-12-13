/*
 * @Author: DI JUNKUN
 * @Date: 2025-11-11
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VERSION_CHECKER_H_
#define _VERSION_CHECKER_H_

#include <nlohmann/json.hpp>
#include <string>

namespace crossdesk {

// SGHdesk 发布仓库（owner/repo），默认值可用环境变量 SGHDESK_UPDATE_REPO 覆盖
std::string UpdateRepo();

// 对应仓库的 releases 页面，用于"访问网站/下载"跳转
std::string UpdateReleasesPageUrl();

nlohmann::json CheckUpdate();

bool IsNewerVersion(const std::string& current, const std::string& latest);

}  // namespace crossdesk

#endif