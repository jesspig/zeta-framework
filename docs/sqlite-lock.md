# SQLite 锁定说明

本仓的 SQLite 持久化层只经钉版子模块引入，构建期不下载任何内容。
本文如实登记锁定方案、哈希锚点与镜像性质。

## 锁定对象

- SQLite 版本：3.55.0
- 子模块路径：libs/sqlite
- 子模块 URL：https://github.com/rhuijben/sqlite-amalgamation.git
- 子模块提交：978c2732d95d1de46fb6128b166cb2f41e1e66e2（tag 3.55.0）
- 官方发布包：https://www.sqlite.org/2026/sqlite-amalgamation-3550000.zip
- 本仓 CMake 直接编译 libs/sqlite/sqlite3.c，不使用镜像自带 CMakeLists.txt。

## 镜像性质（如实表述）

- 该镜像是第三方运营的自动镜像，不是 SQLite 官方组织运营的镜像仓库；
  本仓不把它称为官方运营镜像。
- 官方组织仓 sqlite/sqlite 是经 sqlite.org 页面证实的官方 Git 镜像，但它
  镜像的是规范源码树、没有 CMake 构建面（全版本均无 CMakeLists.txt，
  本机也无 tclsh 可生成 amalgamation），也不存在官方运营的发布包镜像仓；
  因此本仓选择发布包自动镜像，并以密码学校验把内容锚定到官方包，而非
  依赖镜像运营方的信誉。
- 镜像仓提交 978c2732 中 sqlite3.c、sqlite3.h、shell.c、sqlite3ext.h 的
  git blob 与官方发布包解压文件逐字节一致（尖峰核验，见校验记录）。

## 哈希锚点

官方下载页公布的是发布包的 SHA3-256（不是 SHA-256；早期口径中把官方
公布值写成 SHA-256 的说法已予更正）：

- 官方包 SHA3-256：d1ae05ff834bde94ce8d795034d3727ea12fae09711b96703539ba580b824214
  （尖峰实测与 sqlite.org/download.html 公布值一致）
- 官方包 SHA-256（本仓尖峰实测记录）：c3408626159420e3096ff78825648787eb92e3e1250ecbae1ea096cfeb1fd782

四个官方文件按 LF 归一化内容计算的 SHA-256（与官方包解压文件一致）登记在
scripts/sqlite-lock.json 的 files_lf_normalized_sha256 中。Windows
autocrlf 检出会把工作树文件转成 CRLF，因此审计不哈希工作树文件，而是哈希
git blob 内容（blob 本身为 LF），等价于 LF 归一化。

## 审计办法（ctest / CI 可执行）

scripts/audit-sqlite-lock.cmake（以 cmake -P 运行，并注册为 ctest 用例
sqlite_lock_audit）只依赖 cmake 与 git，校验：

1. 子模块 HEAD 与超级项目 gitlink 都等于锁定提交；
2. 四个官方文件的 blob SHA-256 都等于 scripts/sqlite-lock.json 锁定值。

任一不符即非零退出。CI 检出本仓时必须带子模块（git submodule update
--init）；SQLite 类型只出现在本仓内部适配层，不进入公共头。

## 尖峰核验记录（T-01 前置）

- git ls-remote https://github.com/sqlite/sqlite.git：官方 Git 镜像存在，
  version-3.50.4 与 version-3.55.0 tag 可达（退出码 0）。
- git ls-remote --tags https://github.com/rhuijben/sqlite-amalgamation.git：
  tag 3.55.0 指向 978c2732d95d1de46fb6128b166cb2f41e1e66e2（退出码 0）。
- 自 sqlite.org 下载官方包后计算 SHA3-256 与官方公布值一致；镜像四个文件
  与官方包文件逐字节比对一致（SHA-256 见 scripts/sqlite-lock.json）。
- 官方规范树无 CMakeLists.txt 且本机无 tclsh，故不采用构建期生成路线。
