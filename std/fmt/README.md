# import [fmt](https://github.com/naxlang/nax/tree/master/std/fmt/fmt.n)

String formatting and parsing library for formatted input and output operations.

## fn sprintf

```
fn sprintf(string format, ...[any] args):string
```

Format string with arguments and return formatted string.

Format specifiers:
- `%d` - Integer (int, i8, i16, i32, i64, uint, u8, u16, u32, u64)
- `%s` - String
- `%c` - Character (u8)
- `%f` - Float (float, f32, f64) with precision support (e.g., %.2f)
- `%x`, `%X` - Integer in hexadecimal, a negative one in two's complement
- `%v` - Any value (automatic type detection). A float is the shortest text that reads back to the same value, as in JSON: `1.5`, `0.1`, `1000000`, `1e+21`, `1e-7`
- `%%` - Literal percent sign

Width and padding:
- `%5d` - Right-aligned with width 5
- `%05d` - Zero-padded with width 5
- `%.2f` - Float with 2 decimal places
- `%.5d` - At least 5 digits
- `%.5s` - At most 5 characters

The width counts characters and works with every specifier. Width and precision go up to 1000000; a larger one, or a format that ends before the specifier, gives `%!(NOVERB)`.

## fn printf

```
fn printf(string format, ...[any] args)
```

Format and print string to standard output.

Uses the same format specifiers as sprintf.

## fn sscanf

```
fn sscanf(string str, string format, ...[any] args):int
```

Parse formatted string and extract values into arguments.

Format specifiers:
- `%d` - Parse integer
- `%x` - Parse hexadecimal number
- `%o` - Parse octal number
- `%s` - Parse string (non-whitespace characters)
- `%c` - Parse single character or fixed-width string
- `%f` - Parse floating-point number

A number between `%` and the letter is the most characters to read, as in `%3d`. Blanks in front of a value are skipped.

Returns the number of successfully parsed arguments. Parsing stops at the first value that is not of its format or does not fit the type of its argument, and that argument keeps what it had.