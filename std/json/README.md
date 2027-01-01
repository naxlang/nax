# import [json](https://github.com/naxlang/nax/tree/master/std/json/json.n)

JSON serialization and deserialization library for converting between objects and JSON strings.

## fn serialize

```
fn serialize<T>(T object):string!
```

Convert object to json string.

## fn deserialize

```
fn deserialize<T>(string s):T!
```

Convert json string to object. A whole number has to fit its type exactly: a fraction, an exponent or a value out of range is an error, as in Go and Rust.