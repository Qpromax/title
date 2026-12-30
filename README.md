# title

透传命令输出的同时，把最近一行输出实时写入终端标题栏（OSC 0），长任务运行时切换窗口也能从标题栏看到进度。

```sh
some_command | title "任务名"
```

## 构建

```sh
g++ -std=c++17 -O2 -o title main.cpp
```

仅依赖 C++17 标准库与 POSIX，无第三方依赖。

## 用法

```
title [OPTIONS] [PREFIX]
```

位置参数即标题前缀，显示为 `前缀: `。每输出一行更新一次标题，按间隔节流。

| 选项 | 说明 |
| --- | --- |
| `-p, --prefix=PREFIX` | 标题前缀（显示为 `前缀: `） |
| `-i, --interval=MS` | 节流间隔（毫秒），默认 100；`0` 表示每行都更新 |
| `-l, --max-length=N` | 标题最大码点数，默认 120 |
| `--title-fd=N` | 标题写入文件描述符（1=stdout，2=stderr）；默认自动选择 |
| `--no-title` | 不更新标题，只透传数据 |
| `-h, --help` / `-V, --version` | 帮助 / 版本 |

标题输出目标默认自动：stdout 为终端时写 stdout，否则 stderr 为终端时写 stderr，否则写 `/dev/tty`（非阻塞）。`--title-fd` 可显式指定。

## 示例

```sh
sleep 10 | title "休息一下"

some_command | title -p "任务" -i 0 -l 40
```

## 退出码

| 码 | 含义 |
| --- | --- |
| 0 | 正常结束 |
| 1 | 参数错误、读写失败等 |
| 141 | stdout 断管 |
