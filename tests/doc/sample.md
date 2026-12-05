# sample

shapes: a sample module for messer doc.

```messer
import shapes
s = shapes.Square(2.0)
print(s.area())
```

**Contents:** [`Square`](#square), [`Pair`](#pair), [`Color`](#color), [`Shape`](#shape), [`byte_len`](#byte_len), [`scale`](#scale), [`SIDES`](#sides)

## Structs

### `Square`

```messer
struct Square
```

A square.

Fields:

- `side: float` — the length of one side

#### `Square.area`

```messer
fn area() -> float
```

side * side

#### `Square.__eq__`

```messer
fn __eq__(o: Square) -> bool
```

### `Pair`

```messer
struct Pair[T]
```

Two of the same thing.

Fields:

- `a: T`
- `b: T`

## Enums

### `Color`

```messer
enum Color
```

- `Red` — warm
- `Rgb(r: int, g: int, b: int)`

## Interfaces

### `Shape`

```messer
interface Shape
```

Anything with an area.

- `fn area() -> float` — in square units

## Functions

### `byte_len`

```messer
fn byte_len(s: txt) -> int
```

### `scale`

```messer
fn scale(s: Square, k: float) -> Square
```

Scales a square by k, which must be positive:

```messer
scale(Square(1.0), 2.0)   # Square(2.0)
```

## Constants

### `SIDES`

```messer
const SIDES = 4
```

how many sides a square has

