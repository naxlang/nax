# import [json](https://github.com/naxlang/nax/tree/master/std/json/json.n)

JSON 序列化和反序列化库，用于在对象和 JSON 字符串之间进行转换。

## fn serialize

```
fn serialize<T>(T object):string!
```

将对象转换为 JSON 字符串。

- 浮点数输出为能读回同一个值的最短文本：`1.5`、`0.1`、`1e-7`、`1e+21`。无穷大和 nan 以 `json.OUT_OF_RANGE` 出错。
- map 的键可以是字符串、整数或浮点数，数字键带引号输出：`{"1":"a"}`。其他类型的键以 `json.UNSUPPORTED_TYPE` 出错。
- 嵌套超过 1000 层的值（例如包含自身的 map）以 `json.TOO_DEEP` 出错。

## fn deserialize

```
fn deserialize<T>(string s):T!
```

将 JSON 字符串转换为对象。

- 整数必须正好放得进目标类型：带小数、带指数或超出范围都会出错，和 Go、Rust 一致。浮点数取与文本最接近的值。
- map 的键可以是整数或浮点数，从字符串中读出：`{"1":"a"}`。键重复时保留最后一个值。
- `json.number` 保留数字的原文，不丢任何一位。
- 类型中没有的字段会被跳过，文本中没有的字段保持默认值。
- 文本最多 16 MB、256 层，超过时分别以 `json.TOO_LARGE` 和 `json.TOO_DEEP` 出错。