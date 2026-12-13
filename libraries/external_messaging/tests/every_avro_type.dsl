# A message with a field of every type an external message can hold. Only tests use it.

external_topic every_avro_type {
    EveryAvroType
}

enum Colour : i8 {
    Unknown = 0
    Red = 1
    Green = 2
}

message Inner
    i32 number
    optional Colour colour
end

message EveryAvroType (version=1)
    i8 tiny
    i16 small
    i32 medium
    i64 large
    bool flag
    datetime_ns time_ns
    string words
    bytes raw
    Colour colour
    Inner inner
    optional i8 maybe_tiny
    optional i16 maybe_small
    optional i32 maybe_medium
    optional i64 maybe_large
    optional bool maybe_flag
    optional datetime_ns maybe_time_ns
    optional string maybe_words
    optional bytes maybe_raw
    optional Colour maybe_colour
    optional Inner maybe_inner
    optional list<string> maybe_list
    list<i64> numbers
    list<bool> flags
    list<Colour> colours
    list<Inner> inners
    list<list<string>> lists_of_words
end
