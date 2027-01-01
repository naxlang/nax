# import [json](https://github.com/naxlang/nax/tree/master/std/json/json.n)

JSON serialization and deserialization library for converting between objects and JSON strings.

## fn serialize

```
fn serialize<T>(T object):string!
```

Convert object to json string.

- A float is written as the shortest text that reads back to the same value: `1.5`, `0.1`, `1e-7`, `1e+21`. An infinity and a nan are `json.OUT_OF_RANGE`.
- The keys of a map are strings, whole numbers or floats; numbers stand in quotes: `{"1":"a"}`. Other keys are `json.UNSUPPORTED_TYPE`.
- A value nested deeper than 1000 levels, such as a map that holds itself, is `json.TOO_DEEP`.

## fn deserialize

```
fn deserialize<T>(string s):T!
```

Convert json string to object.

- A whole number has to fit its type exactly: a fraction, an exponent or a value out of range is an error, as in Go and Rust. A float is the value nearest to the text.
- A map can have whole numbers or floats as keys, they are read out of the strings: `{"1":"a"}`. Of a repeated key the last value holds.
- A `json.number` keeps the text of the number, so that none of its digits are lost.
- Fields that the type does not have are skipped. Fields that the text does not have keep their default.
- The text has at most 16 MB and 256 levels, otherwise it is `json.TOO_LARGE` or `json.TOO_DEEP`.