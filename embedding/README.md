# C Embedding Server — BGE 句向量服务

## 项目概述

用纯 C 实现 BGE-small-zh-v1.5 句向量服务，功能等价于 Python `sentence_transformers` + FastAPI。核心组件：

| 组件 | 作用 | 来源 |
|------|------|------|
| `libtokenizers_c.a` | HuggingFace 分词器 C 静态库 | 自己写 Rust FFI 包装层编译 |
| `onnxruntime/` | ONNX Runtime 推理引擎 | 官方预编译包 |
| `bge-small-zh-v1.5.onnx` | BGE 模型 (ONNX 格式) | PyTorch 模型导出 |
| `tokenizer.json` | 分词器词表 | HuggingFace 下载 |

---

## 1. 环境准备

```bash
# 创建工作目录
mkdir -p /home/zzzgw/libtokenizers
cd /home/zzzgw/libtokenizers
```

---

## 2. 下载 ONNX Runtime（官方预编译包）

```bash
# 下载 Linux x64 CPU 版本
wget https://github.com/microsoft/onnxruntime/releases/download/v1.19.2/onnxruntime-linux-x64-1.19.2.tgz

# 解压
tar zxvf onnxruntime-linux-x64-1.19.2.tgz

# 重命名
mv onnxruntime-linux-x64-1.19.2 onnxruntime

# 删除压缩包
rm -f onnxruntime-linux-x64-1.19.2.tgz
```

**作用**：ONNX Runtime 是微软的模型推理引擎，我们用它加载 `.onnx` 模型文件执行推理。头文件在 `onnxruntime/include/`，动态库在 `onnxruntime/lib/`。

目录结构：
```
onnxruntime/
├── include/
│   └── onnxruntime_c_api.h    ← C API 头文件
└── lib/
    ├── libonnxruntime.so       ← 动态库 (运行时链接)
    └── ...
```

---

## 3. 安装 Rust 并配置国内镜像

```bash
# 用清华镜像安装 Rust（加速下载）
export RUSTUP_DIST_SERVER=https://mirrors.tuna.tsinghua.edu.cn/rustup
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y --no-modify-path

# 激活 Rust 环境
source $HOME/.cargo/env

# 配置 crate 下载镜像（sparse 协议比 git 快）
mkdir -p $HOME/.cargo
cat > $HOME/.cargo/config.toml << 'EOF'
[source.crates-io]
replace-with = 'tuna'

[source.tuna]
registry = 'sparse+https://mirrors.tuna.tsinghua.edu.cn/crates.io-index/'
EOF
```

**作用**：Rust 是临时编译工具。`tokenizers` 是 Rust 写的库，我们需要从它的 Rust 源码编译出 C 语言能链接的静态库。镜像加速避免从 GitHub 拉取超时。

---

## 4. 为什么需要 libtokenizers_c.a（关键背景）

**HuggingFace tokenizers 是用 Rust 写的**。官方仓库 `https://github.com/huggingface/tokenizers` 提供 Python 绑定和 Node.js 绑定，但**没有提供 C 绑定**。

我们需要的 C API 是：
```c
TokenizerHandle* tokenizer_load(const char* path);           // 加载 tokenizer.json
int64_t*        tokenizer_encode(Handle*, const char* text, size_t* len);  // 分词
void            tokenizer_free(Handle*);                     // 释放
void            tokenizer_free_ids(int64_t* ptr, size_t len); // 释放 token 数组
```

所以必须自己写一层 Rust FFI（Foreign Function Interface）包装：

```
tokenizers Rust 库  →  Rust FFI 包装层 (tokenizers-c)  →  libtokenizers_c.a  →  C 代码链接
```

---

## 5. 编译 libtokenizers_c.a（核心步骤）

### 5.1 创建 Rust FFI 项目

```bash
mkdir -p tokenizers-c/src
```

**Cargo.toml**（Rust 项目配置）：
```toml
[package]
name = "tokenizers-c"
version = "0.1.0"
edition = "2021"

[lib]
crate-type = ["staticlib"]          # 编译为 .a 静态库

[dependencies]
tokenizers = { version = "0.23", default-features = false, features = ["onig"] }

[profile.release]
lto = true                           # 链接时优化
opt-level = "s"                      # 体积优化
strip = true                         # 去除调试符号
```

**说明**：
- `crate-type = ["staticlib"]` → 输出 `libtokenizers_c.a` 静态库
- `tokenizers` 依赖是 HuggingFace 的 Rust 分词库
- `features = ["onig"]` → 启用正则引擎（WordPiece 分词需要）

### 5.2 src/lib.rs（Rust FFI 包装代码）

```rust
use std::ffi::CStr;
use std::os::raw::c_char;
use std::ptr;
use tokenizers::Tokenizer;

pub struct TokenizerHandle { inner: Tokenizer }

#[no_mangle]
pub extern "C" fn tokenizer_load(path: *const c_char) -> *mut TokenizerHandle {
    if path.is_null() { return ptr::null_mut(); }
    let path_str = match unsafe { CStr::from_ptr(path) }.to_str() {
        Ok(s) => s,
        Err(_) => return ptr::null_mut(),
    };
    match Tokenizer::from_file(path_str) {
        Ok(inner) => Box::into_raw(Box::new(TokenizerHandle { inner })),
        Err(_) => ptr::null_mut(),
    }
}

#[no_mangle]
pub extern "C" fn tokenizer_encode(
    handle: *mut TokenizerHandle,
    text: *const c_char,
    len: *mut usize,
) -> *mut i64 {
    let h = unsafe { &*handle };
    let text_str = unsafe { CStr::from_ptr(text) }.to_str().unwrap();
    
    // 第二个参数 true = 自动添加 [CLS] 和 [SEP] 特殊 token
    // BERT 模型必须有这两个 token，否则输出完全错误
    let encoding = h.inner.encode(text_str, true).unwrap();
    
    let ids: Vec<i64> = encoding.get_ids().iter().map(|&x| x as i64).collect();
    unsafe { *len = ids.len() };
    let mut boxed = ids.into_boxed_slice();
    let ptr = boxed.as_mut_ptr();
    std::mem::forget(boxed);
    ptr
}

#[no_mangle]
pub extern "C" fn tokenizer_free(handle: *mut TokenizerHandle) {
    if !handle.is_null() { unsafe { let _ = Box::from_raw(handle); } }
}

#[no_mangle]
pub extern "C" fn tokenizer_free_ids(ptr: *mut i64, len: usize) {
    if !ptr.is_null() && len > 0 {
        unsafe { let _ = Vec::from_raw_parts(ptr, len, len); }
    }
}
```

**关键点**：
- `#[no_mangle]` → 函数名不被 Rust 编译器改名，C 代码可以直接调用
- `extern "C"` → 使用 C ABI 调用约定
- `encode(text, true)` → **第二个参数必须是 `true`**，自动添加 `[CLS]` 和 `[SEP]`。如果设 `false`，BERT 模型接收到的输入格式错误，输出向量完全不可用
- `Box::into_raw` / `std::mem::forget` → 把 Rust 堆内存所有权转移给 C 代码管理

### 5.3 编译

```bash
cd tokenizers-c
source $HOME/.cargo/env
cargo build --release
```

输出文件：`target/release/libtokenizers_c.a`（约 14MB，含 tokenizers + oniguruma 正则引擎）

### 5.4 生成 C 头文件

**tokenizers_c.h**：
```c
#ifndef TOKENIZERS_C_H
#define TOKENIZERS_C_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" { #endif

typedef struct TokenizerHandle TokenizerHandle;

TokenizerHandle* tokenizer_load(const char* path);
int64_t* tokenizer_encode(TokenizerHandle* handle, const char* text, size_t* len);
void tokenizer_free(TokenizerHandle* handle);
void tokenizer_free_ids(int64_t* ptr, size_t len);

#ifdef __cplusplus
} #endif
#endif
```

### 5.5 安装到工作目录

```bash
cp target/release/libtokenizers_c.a /home/zzzgw/libtokenizers/
cp tokenizers_c.h /home/zzzgw/libtokenizers/
```

---

## 6. 导出 BGE 模型为 ONNX 格式

```bash
# 安装 Python 依赖
pip3 install transformers onnx onnxruntime torch

# 执行导出脚本
python3 -c "
import torch
from transformers import AutoModel, AutoTokenizer
import onnx

MODEL_NAME = 'BAAI/bge-small-zh-v1.5'
OUT_DIR = '/home/zzzgw/libtokenizers'

# 下载模型和分词器
tokenizer = AutoTokenizer.from_pretrained(MODEL_NAME)
model = AutoModel.from_pretrained(MODEL_NAME)
model.eval()

# 保存 tokenizer.json（C 代码用）
tokenizer.save_pretrained(OUT_DIR)

# 导出 ONNX（动态 batch/seq_len）
dummy_ids = torch.randint(0, 1000, (1, 128))
dummy_mask = torch.ones(1, 128, dtype=torch.int64)
onnx_path = OUT_DIR + '/bge-small-zh-v1.5.onnx'

torch.onnx.export(
    model, (dummy_ids, dummy_mask),
    onnx_path,
    input_names=['input_ids', 'attention_mask'],
    output_names=['last_hidden_state'],
    dynamic_axes={
        'input_ids': {0: 'batch_size', 1: 'seq_len'},
        'attention_mask': {0: 'batch_size', 1: 'seq_len'},
        'last_hidden_state': {0: 'batch_size', 1: 'seq_len'},
    },
    opset_version=14,
)

# 合并外部数据到单一文件
merged = onnx.load(onnx_path, load_external_data=True)
onnx.save(merged, onnx_path, save_as_external_data=False)
print('ONNX model saved:', onnx_path)
"
```

**说明**：
- `torch.onnx.export` → 把 PyTorch 模型转为 ONNX 格式
- `dynamic_axes` → 支持变长输入（不同句子长度不同），不加这个每条句子必须固定长度
- `opset_version=14` → ONNX 算子集版本
- `onnx.save(save_as_external_data=False)` → 权重合并到单个文件（否则会产生 .onnx.data 外部文件）

**ONNX 模型输出**：`last_hidden_state`，形状 `(batch, seq_len, 768)`。
它不是句子向量，是每个 token 的隐藏状态。需要自己做 mean pooling + L2 归一化。

---

## 7. C 程序编译

每个子目录有独立的 `build.sh`，一键编译。

### 7.1 HTTP 服务器

```bash
cd src/server
bash build.sh          # 编译 → ./bge_embedding
./bge_embedding        # 默认 8089 端口
./bge_embedding 9999   # 指定端口
```

### 7.2 Demo / 测试

```bash
cd test/demo
bash build.sh          # 编译 → ./demo
./demo                 # 单句→向量

cd test/similarity
bash build.sh          # 编译 → ./similarity_demo
./similarity_demo      # 多组句子相似度
```

### 7.3 编译命令详解

以 `test/demo` 为例：

```bash
gcc demo.c -o demo \
    -I../../deps/onnxruntime/include \   # ONNX Runtime 头文件
    -L../../deps/onnxruntime/lib \       # ONNX Runtime 库路径
    -I../../deps/include \               # tokenizers_c.h
    -L../../deps/lib \                   # libtokenizers_c.a
    -ltokenizers_c \                     # 链接分词静态库
    -lonnxruntime \                      # 链接 ORT 动态库
    -lpthread -ldl -lm \                 # 系统库
    -Wl,-rpath,../../deps/onnxruntime/lib \  # 运行时 .so 搜索路径
    -Wno-unused-result                   # 抑制 ORT 返回值未检查警告
```

| 参数 | 含义 |
|------|------|
| `-I../../deps/onnxruntime/include` | ONNX Runtime 头文件搜索路径 |
| `-L../../deps/onnxruntime/lib` | ONNX Runtime 库文件搜索路径 |
| `-I../../deps/include` | 当前目录头文件 (tokenizers_c.h) |
| `-L../../deps/lib` | 当前目录库文件 (libtokenizers_c.a) |
| `-ltokenizers_c` | 链接分词静态库 → `libtokenizers_c.a` |
| `-lonnxruntime` | 链接 ONNX Runtime 动态库 → `libonnxruntime.so` |
| `-lpthread -ldl -lm` | 系统库：线程、动态加载、数学 |
| `-Wl,-rpath,...` | 运行时从相对路径找 .so 文件 |
| `-Wno-unused-result` | 抑制 ORT API 返回值未检查的警告 |

---

## 8. 目录结构

```
embedding/                              # 本项目 Kvstore 的文本转向量子模块
│
├── README.md                          # 本文件
│
├── kvs_embedding.h                    # 封装层 API 头文件
│   │                                   #   kvs_embedding_init()        — 进程启动时加载模型
│   │                                   #   kvs_embedding_destroy()     — 进程退出时释放
│   │                                   #   kvs_embedding_text_to_vec() — 文本 → 512 维向量
│   └── kvs_embedding.c                # 封装层实现（init / text_to_vec / destroy）
│
├── deps/                              # 第三方依赖（不改动）
│   ├── onnxruntime/                   # ONNX Runtime v1.19.2 预编译包
│   │   ├── include/
│   │   │   └── onnxruntime_c_api.h    # C API 头文件
│   │   └── lib/
│   │       └── libonnxruntime.so      # 动态库（运行时链接）
│   ├── include/
│   │   └── tokenizers_c.h             # 分词器 C 头文件
│   └── lib/
│       └── libtokenizers_c.a          # 分词器 C 静态库（Rust FFI，add_special_tokens=true）
│
├── models/                            # 模型文件
│   ├── bge-small-zh-v1.5.onnx         # BGE ONNX 模型 (92MB, 512 维)
│   └── tokenizer.json                 # 分词器词表 (429KB)
│
└── test/                              # 独立测试样例
    └── demo/                          # 单句→向量 Demo（验证环境可用）
        ├── demo.c
        └── build.sh
```

---

## 9. 使用方式

### 9.1 Kvstore 项目内集成

`kvs_embedding.c` 在 `init_kvengine()` 时被加载，SETV/GETV 命令自动调用 `kvs_embedding_text_to_vec()` 将 key 文本转为 512 维向量做余弦相似度检索。

编译时已通过 `Makefile` 将 `deps/` 的库和头文件链接到主程序，无需单独操作。

### 9.2 独立测试 Demo

验证 embedding 环境是否正常：

```bash
cd embedding/test/demo
bash build.sh       # 编译
./demo              # 单句文本 → 512 维向量
```

---

## 10. 数据流全链路

```
输入文本: "哈希是啥"
    │
    ▼
tokenizer_encode()                     # 调用 libtokenizers_c.a
    │ add_special_tokens=true
    │ → [CLS] 哈 希 是 啥 [SEP]
    │ → [101, 3297, 3004, 3221, 2936, 102]
    ▼
ONNX 推理                              # 调用 libonnxruntime.so
    │ input:  (1, 6) int64
    │ output: (1, 6, 768) float32  ← last_hidden_state
    ▼
Mean Pooling                           # C 手写
    │ emb[d] = Σₜ hidden[t][d] × mask[t] / Σₜ mask[t]
    │ → (768,) float32
    ▼
L2 Normalize                           # C 手写
    │ emb = emb / ||emb||₂
    │ → (768,) 归一化向量
    ▼
输出: 512 维句向量 (BGE-small 是 512 维)
```

---

## 11. 与 Python 版本的差异

| | C (ONNX Runtime) | Python (PyTorch) |
|---|---|---|
| 模型权重 | 同一份 BGE-small-zh-v1.5 | 同一份 |
| 分词器 | 同一个 tokenizer.json | 同一个 |
| 推理引擎 | ONNX Runtime | PyTorch |
| 中文相似度差异 | 基准 | 0.2%~3%（正常） |
| 原因 | — | ONNX 和 PyTorch 的 GELU/LayerNorm 算子实现不同 |

差异在检索任务中不影响排序结果，C 版可正常使用。

---

## 12. 重要教训

**`add_special_tokens` 必须为 `true`**。BERT 架构模型预训练时 100% 的样本都是 `[CLS] text [SEP]` 格式。如果不加：

- 位置编码全部移位（每个 token 学的是在特定位置，缺了 [CLS] 就全错了）
- Self-attention 矩阵形状不对（N 变成 N-2）
- 输出向量实际是噪音，语义相似的任务全废

验证过程：把 Python 版临时改成不加特殊 token，结果 0.637 和 C 的 bug 版精确一致，证实根因。
