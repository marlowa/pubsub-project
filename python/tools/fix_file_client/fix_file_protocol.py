# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""FIX message processing, framing, parsing, and display support."""

from __future__ import annotations

import re
import secrets
import threading
import time
from dataclasses import dataclass
from datetime import datetime, timezone
from typing import Callable

SOH = b"\x01"
FIX_MESSAGE_PREFIX = b"8=FIXT.1.1\x019="
VISIBLE_SEPARATOR = "|"
FUNCTION_PATTERN = re.compile(r"\$\{([A-Za-z][A-Za-z0-9_]*)\(([^()]*)\)\}")
NAME_PATTERN = re.compile(r"[A-Za-z][A-Za-z0-9_]*\Z")


class FixFileClientError(Exception):
    """Base exception for the FIX file client."""


class FixFromFileProcessingError(FixFileClientError):
    """Raised when a source FIX line cannot be processed."""


class FixProtocolError(FixFileClientError):
    """Raised when an inbound FIX message violates the expected protocol."""


@dataclass(frozen=True)
class SourceLocation:
    """Identify the source file and physical line number for a FIX message."""

    file_name: str
    line_number: int

    def prefix(self) -> str:
        """Return a compiler-style source prefix."""
        return f"{self.file_name}:{self.line_number}"


@dataclass(frozen=True)
class MessageProcessingContext:
    """Provide session values used while expanding one source message."""

    outbound_sequence_number: int
    inbound_sequence_number: int | None = None
    source_location: SourceLocation | None = None
    repetition_number: int | None = None


@dataclass(frozen=True)
class SessionMessageRequest:
    """Describe one generated FIX session message."""

    msg_type: str
    sequence_number: int
    sender_comp_id: str
    target_comp_id: str
    extra_fields: tuple[tuple[str, str], ...] = ()


@dataclass(frozen=True)
class ProcessedFixMessage:
    """Contain a processed FIX message and key session fields."""

    wire_bytes: bytes
    msg_type: str
    sequence_number: int
    sender_comp_id: str
    target_comp_id: str
    heart_bt_int: int | None = None
    source_location: SourceLocation | None = None
    repetition_number: int | None = None


@dataclass(frozen=True)
class ExpandedFunctions:
    """Provide values available to functions in one source message."""

    context: MessageProcessingContext
    message_time: str


class FixValueStore:
    """Store command-line and generated named values."""

    def __init__(self, definitions: dict[str, str]) -> None:
        """Initialise the value store with validated definitions."""
        self._values = dict(definitions)
        self._block_values: dict[str, str] | None = None

    def begin_repeat_iteration(self) -> None:
        """Create an empty value scope for one repeat-block iteration."""
        if self._block_values is not None:
            raise FixFromFileProcessingError("nested repeat value scopes are not permitted")
        self._block_values = {}

    def end_repeat_iteration(self) -> None:
        """Discard values assigned during the current repeat-block iteration."""
        self._block_values = None

    def assign_uid(self, name: str, provider: Callable[[], str] | None = None) -> str:
        """Assign a fresh UID to a block-local name."""
        if self._block_values is None:
            raise FixFromFileProcessingError("assignment is only permitted inside a repeat block")
        if name in self._values:
            raise FixFromFileProcessingError(
                f"block value '{name}' conflicts with a persistent or command-line value"
            )
        value = provider() if provider is not None else secrets.token_hex(8)
        self._block_values[name] = value
        return value

    def generate_uid(
        self, name: str | None = None, provider: Callable[[], str] | None = None
    ) -> str:
        """Generate a fresh 16-character hexadecimal UID and optionally name it."""
        if name is not None and name in self._values:
            raise FixFromFileProcessingError(f"value '{name}' is already defined")
        value = provider() if provider is not None else secrets.token_hex(8)
        if name is not None:
            self._values[name] = value
        return value

    def value(self, name: str) -> str:
        """Return a named value or raise a processing error."""
        if self._block_values is not None and name in self._block_values:
            return self._block_values[name]
        try:
            return self._values[name]
        except KeyError as exception:
            raise FixFromFileProcessingError(
                f"no value has been defined for '{name}'"
            ) from exception


@dataclass(frozen=True)
class _CompiledLine:
    """Cache the static structure of one distinct source line.

    Literal source lines are identical on every render except for tag 34, so
    their parsed fields are stored once. Lines containing ${...} functions are
    marked as dynamic and fall through to the original expansion path.
    """

    raw_line: str
    has_functions: bool
    static_fields: tuple[tuple[str, str], ...] | None
    sequence_position: int


def _compile_line(stripped_line: str) -> _CompiledLine:
    """Compile one source line into a cacheable form."""
    if FUNCTION_PATTERN.search(stripped_line) is not None:
        return _CompiledLine(stripped_line, True, None, -1)
    fields = parse_source_fields(stripped_line)
    positions = [i for i, field in enumerate(fields) if field[0] == "34"]
    if len(positions) != 1:
        raise FixFromFileProcessingError(
            "message must contain exactly one MsgSeqNum(34) field"
        )
    return _CompiledLine(stripped_line, False, tuple(fields), positions[0])


# The functions a template evaluates itself, each with the kind of argument it takes: none, an optional name, or a name.
_TEMPLATE_FUNCTIONS = {"now": "none", "seqNum": "none", "seqnum": "none", "inboundSeqNum": "none", "uid": "optional name",
                       "value": "name"}
# The header fields a message must hold exactly once, and HeartBtInt(108), which it may hold once.
_REQUIRED_ONCE = ("8", "34", "35", "49", "56")


@dataclass(frozen=True, slots=True)
class _Slot:
    """One function call in a template: the position in the template's pieces its result goes to, and the call."""

    position: int
    function: str
    name: str | None


@dataclass(frozen=True)
class _Template:
    """A source line with functions, split once into the pieces of the message body it makes.

    The body, every field but BeginString(8), BodyLength(9) and CheckSum(10), each ending in SOH, is the join of
    pieces: fixed text, and one empty piece for each function call and for the value of MsgSeqNum(34), which rendering
    fills in. Each header field the session reads is a range of pieces, so that its value is read from the rendered
    pieces rather than by parsing the message again.
    """

    begin_string: str
    pieces: tuple[str, ...]
    slots: tuple[_Slot, ...]
    sequence_position: int
    uses_now: bool
    # For each of MsgType, SenderCompID, TargetCompID and HeartBtInt present: (tag, first piece, piece after the last).
    value_ranges: tuple[tuple[str, int, int], ...]


def _split_value(value: str) -> list[tuple[str, str | None, str | None]] | None:
    """The parts of one field value: (text, None, None) for fixed text and ("", function, argument) for a call; None if
    the value holds anything a template does not evaluate exactly as the expansion path would."""
    parts: list[tuple[str, str | None, str | None]] = []
    position = 0
    for match in FUNCTION_PATTERN.finditer(value):
        name, argument = match.group(1), match.group(2).strip()
        kind = _TEMPLATE_FUNCTIONS.get(name)
        if kind is None or (kind == "none" and argument) or (kind == "name" and NAME_PATTERN.fullmatch(argument) is None):
            return None
        if kind == "optional name" and argument and NAME_PATTERN.fullmatch(argument) is None:
            return None
        if match.start() > position:
            parts.append((value[position:match.start()], None, None))
        parts.append(("", name, argument or None))
        position = match.end()
    rest = value[position:]
    if "${" in rest or "${" in "".join(text for text, _, _ in parts):
        return None
    if rest:
        parts.append((rest, None, None))
    return parts


def _template_fields(line: str) -> list[tuple[str, list[tuple[str, str | None, str | None]]]] | None:
    """The fields of @p line, a source line with functions, each with its value split by _split_value; or None if the
    line is malformed in any way, or uses functions somewhere a template cannot reproduce exactly: in BeginString,
    BodyLength or CheckSum, or with a separator inside a call. The expansion path then reports the fault with the
    message it has always given."""
    if any(VISIBLE_SEPARATOR in match.group(0) for match in FUNCTION_PATTERN.finditer(line)):
        return None
    try:
        fields = parse_source_fields(line)
    except FixFromFileProcessingError:
        return None
    tags = [tag for tag, _ in fields]
    if any(tags.count(tag) != 1 for tag in _REQUIRED_ONCE) or tags.count("108") > 1:
        return None
    result = []
    for tag, value in fields:
        parts = _split_value(value)
        if parts is None or (tag in ("8", "9", "10") and any(function is not None for _, function, _ in parts)):
            return None
        result.append((tag, parts))
    return result


def _compile_template(line: str) -> _Template | None:
    """The template for @p line, a source line with functions, or None if it must go through the expansion path, as
    _template_fields decides."""
    fields = _template_fields(line)
    if fields is None:
        return None
    pieces: list[str] = []
    slots: list[_Slot] = []
    ranges: list[tuple[str, int, int]] = []
    sequence_position = -1
    for tag, parts in fields:
        if tag in ("8", "9", "10"):
            continue
        pieces.append(f"{tag}=")
        if tag == "34":
            sequence_position = len(pieces)
            pieces.append("")
        else:
            start = len(pieces)
            for text, function, argument in parts:
                if function is not None:
                    slots.append(_Slot(len(pieces), function, argument))
                pieces.append(text)
            if tag in ("35", "49", "56", "108") and all(tag != earlier for earlier, _, _ in ranges):
                ranges.append((tag, start, len(pieces)))
        pieces.append("\x01")
    begin_string = next("".join(text for text, _, _ in parts) for tag, parts in fields if tag == "8")
    return _Template(begin_string, tuple(pieces), tuple(slots), sequence_position,
                     any(slot.function == "now" for slot in slots), tuple(ranges))


class FixFromFileMessageProcessor:
    """Convert one file-format FIX line into a wire-format FIX message."""

    def __init__(
        self,
        value_store: FixValueStore,
        now_provider: Callable[[], str] | None = None,
        uid_provider: Callable[[], str] | None = None,
        *,
        compile_templates: bool = True,
    ) -> None:
        """Initialise function providers and named values.

        A line with functions is compiled into a template the first time it is processed, and later processed from it,
        which gives the same message as expanding the functions in the line each time at a fraction of the cost. With
        @p compile_templates False every such line is expanded instead; the tests use that to compare the two."""
        self._value_store = value_store
        self._now_provider = now_provider or format_current_time
        self._uid_provider = uid_provider
        self._compile_lock = threading.Lock()
        self._compiled: dict[str, _CompiledLine] = {}
        # The template compiled for each source line with functions, or None for a line that has none; None in place of
        # the whole dictionary when templates are not to be used.
        self._templates: dict[str, _Template | None] | None = {} if compile_templates else None
        self._function_handlers = {
            "now": self._evaluate_now,
            "seqnum": self._evaluate_outbound_sequence,
            "seqNum": self._evaluate_outbound_sequence,
            "inboundSeqNum": self._evaluate_inbound_sequence,
            "uid": self._evaluate_uid,
            "value": self._evaluate_value,
        }

    def _compiled_line(self, stripped_line: str) -> _CompiledLine:
        """Return the cached compiled form of one source line, compiling on miss."""
        compiled = self._compiled.get(stripped_line)
        if compiled is not None:
            return compiled
        with self._compile_lock:
            compiled = self._compiled.get(stripped_line)
            if compiled is None:
                compiled = _compile_line(stripped_line)
                self._compiled[stripped_line] = compiled
            return compiled

    def process(
        self, line: str, context: MessageProcessingContext
    ) -> ProcessedFixMessage:
        """Expand, validate, and frame one complete source FIX message."""
        stripped_line = line.strip()
        if not stripped_line:
            raise FixFromFileProcessingError("FIX message is empty")
        compiled = self._compiled_line(stripped_line)
        if compiled.has_functions:
            template = self._template(stripped_line)
            if template is not None:
                return self._render(template, context)
            functions = ExpandedFunctions(context, self._now_provider())
            fields = parse_source_fields(self._expand_functions(stripped_line, functions))
            fields = replace_sequence_number(fields, context.outbound_sequence_number)
        else:
            assert compiled.static_fields is not None
            fields = list(compiled.static_fields)
            fields[compiled.sequence_position] = ("34", str(context.outbound_sequence_number))
        fields = [field for field in fields if field[0] not in {"9", "10"}]
        metadata = extract_message_metadata(fields, context.outbound_sequence_number)
        wire_bytes = frame_message(fields)
        return ProcessedFixMessage(
            wire_bytes,
            metadata.msg_type,
            metadata.sequence_number,
            metadata.sender_comp_id,
            metadata.target_comp_id,
            metadata.heart_bt_int,
            context.source_location,
            context.repetition_number,
        )

    def _template(self, stripped_line: str) -> _Template | None:
        """The template for one source line with functions, compiled on first use, or None if it has none or templates
        are not to be used."""
        if self._templates is None:
            return None
        try:
            return self._templates[stripped_line]
        except KeyError:
            with self._compile_lock:
                return self._templates.setdefault(stripped_line, _compile_template(stripped_line))

    def _render(self, template: _Template, context: MessageProcessingContext) -> ProcessedFixMessage:
        """The message @p template makes in @p context: each function evaluated in the order it appears in the line, as
        the expansion path evaluates them, and every ${now()} in the message given the same time."""
        pieces = list(template.pieces)
        pieces[template.sequence_position] = str(context.outbound_sequence_number)
        message_time = self._now_provider() if template.uses_now else ""
        for slot in template.slots:
            pieces[slot.position] = self._evaluate_slot(slot, context, message_time)
        try:
            body = "".join(pieces).encode("ascii")
        except UnicodeEncodeError as exception:
            raise FixFromFileProcessingError("FIX fields must contain ASCII characters only") from exception
        head = f"8={template.begin_string}\x019={len(body):04d}\x01".encode("ascii")
        message = head + body
        values = {tag: "".join(pieces[start:end]) for tag, start, end in template.value_ranges}
        heartbeat_value = values.get("108")
        try:
            heart_bt_int = int(heartbeat_value) if heartbeat_value is not None else None
        except ValueError as exception:
            raise FixFromFileProcessingError(f"HeartBtInt(108) is not an integer: '{heartbeat_value}'") from exception
        return ProcessedFixMessage(
            message + f"10={sum(message) % 256:03d}\x01".encode("ascii"),
            values["35"],
            context.outbound_sequence_number,
            values["49"],
            values["56"],
            heart_bt_int,
            context.source_location,
            context.repetition_number,
        )

    def _evaluate_slot(self, slot: _Slot, context: MessageProcessingContext, message_time: str) -> str:
        """The value of one function call in a template, as the expansion path's handler for it would give."""
        if slot.function == "now":
            return message_time
        if slot.function in ("seqNum", "seqnum"):
            return str(context.outbound_sequence_number)
        if slot.function == "inboundSeqNum":
            if context.inbound_sequence_number is None:
                raise FixFromFileProcessingError(
                    "function 'inboundSeqNum' is only available when processing an inbound message"
                )
            return str(context.inbound_sequence_number)
        if slot.function == "uid":
            return self._value_store.generate_uid(slot.name, self._uid_provider)
        assert slot.name is not None
        return self._value_store.value(slot.name)

    def begin_repeat_iteration(self) -> None:
        """Begin a block-local value scope."""
        self._value_store.begin_repeat_iteration()

    def end_repeat_iteration(self) -> None:
        """End the current block-local value scope."""
        self._value_store.end_repeat_iteration()

    def assign_block_value(self, name: str, expression: str) -> None:
        """Evaluate one deliberately limited repeat-block assignment."""
        validate_name("assignment", name)
        if expression != "${uid()}":
            raise FixFromFileProcessingError(
                f"unsupported assignment expression: '{expression}'"
            )
        self._value_store.assign_uid(name, self._uid_provider)

    def expand_repeat_count(self, text: str) -> str:
        """Return a repeat count's text with a ${value(name)} expression replaced by its value.

        A repeat count is either a number written in the file or ${value(name)}, the value of a
        -D/--define option or of an assignment, so that one file can be run with any count. No
        other function is accepted, because none of them yields a count. Text without an
        expression is returned unchanged, and parse_repeat_count checks that it is a number.
        """
        match = FUNCTION_PATTERN.fullmatch(text)
        if match is None:
            return text
        if match.group(1) != "value":
            raise FixFromFileProcessingError(
                f"repeat count may only be a number or ${{value(name)}}, not '{text}'"
            )
        return self._value_store.value(validate_required_name("value", match.group(2).strip()))

    def generate_session_message(self, request: SessionMessageRequest) -> ProcessedFixMessage:
        """Generate a session message using the normal processing path."""
        fields = [
            "8=FIXT.1.1", "9=0000", f"35={request.msg_type}",
            f"34={request.sequence_number}", "52=${now()}",
            f"49={request.sender_comp_id}", f"56={request.target_comp_id}",
        ]
        fields.extend(f"{tag}={value}" for tag, value in request.extra_fields)
        fields.append("10=000")
        return self.process(
            VISIBLE_SEPARATOR.join(fields) + VISIBLE_SEPARATOR,
            MessageProcessingContext(request.sequence_number),
        )

    def _expand_functions(self, line: str, functions: ExpandedFunctions) -> str:
        """Expand all supported functions in one source line."""
        position = 0
        result: list[str] = []
        for match in FUNCTION_PATTERN.finditer(line):
            result.append(line[position:match.start()])
            name, argument = match.group(1), match.group(2).strip()
            try:
                handler = self._function_handlers[name]
            except KeyError as exception:
                raise FixFromFileProcessingError(f"unknown function '{name}'") from exception
            result.append(handler(argument, functions))
            position = match.end()
        result.append(line[position:])
        expanded = "".join(result)
        if "${" in expanded:
            raise FixFromFileProcessingError("malformed or unsupported function expression")
        return expanded

    @staticmethod
    def _evaluate_now(argument: str, functions: ExpandedFunctions) -> str:
        require_no_argument("now", argument)
        return functions.message_time

    @staticmethod
    def _evaluate_outbound_sequence(argument: str, functions: ExpandedFunctions) -> str:
        require_no_argument("seqnum", argument)
        return str(functions.context.outbound_sequence_number)

    @staticmethod
    def _evaluate_inbound_sequence(argument: str, functions: ExpandedFunctions) -> str:
        require_no_argument("inboundSeqNum", argument)
        if functions.context.inbound_sequence_number is None:
            raise FixFromFileProcessingError(
                "function 'inboundSeqNum' is only available when processing an inbound message"
            )
        return str(functions.context.inbound_sequence_number)

    def _evaluate_uid(self, argument: str, _functions: ExpandedFunctions) -> str:
        name = validate_optional_name("uid", argument)
        return self._value_store.generate_uid(name, self._uid_provider)

    def _evaluate_value(self, argument: str, _functions: ExpandedFunctions) -> str:
        return self._value_store.value(validate_required_name("value", argument))


@dataclass(frozen=True)
class MessageMetadata:
    """Contain metadata extracted from an ordered field sequence."""

    msg_type: str
    sequence_number: int
    sender_comp_id: str
    target_comp_id: str
    heart_bt_int: int | None


def extract_message_metadata(
    fields: list[tuple[str, str]], expected_sequence_number: int
) -> MessageMetadata:
    """Extract and validate fields required by the session."""
    sequence_value = single_value(fields, "34", "MsgSeqNum(34)")
    try:
        sequence_number = int(sequence_value)
    except ValueError as exception:
        raise FixFromFileProcessingError(
            f"MsgSeqNum(34) is not an integer: '{sequence_value}'"
        ) from exception
    if sequence_number != expected_sequence_number:
        raise FixFromFileProcessingError(
            f"MsgSeqNum(34) must be {expected_sequence_number}, but the processed value is {sequence_number}"
        )
    heartbeat_value = optional_single_value(fields, "108")
    try:
        heart_bt_int = int(heartbeat_value) if heartbeat_value is not None else None
    except ValueError as exception:
        raise FixFromFileProcessingError(
            f"HeartBtInt(108) is not an integer: '{heartbeat_value}'"
        ) from exception
    return MessageMetadata(
        single_value(fields, "35", "MsgType(35)"),
        sequence_number,
        single_value(fields, "49", "SenderCompID(49)"),
        single_value(fields, "56", "TargetCompID(56)"),
        heart_bt_int,
    )


def parse_source_fields(line: str) -> list[tuple[str, str]]:
    """Parse source fields while preserving order and duplicate tags."""
    raw_fields = line.split(VISIBLE_SEPARATOR)
    if raw_fields and not raw_fields[-1]:
        raw_fields.pop()
    fields: list[tuple[str, str]] = []
    for raw_field in raw_fields:
        if not raw_field or "=" not in raw_field:
            raise FixFromFileProcessingError(f"invalid FIX field: '{raw_field}'")
        tag, value = raw_field.split("=", 1)
        if not tag.isdigit():
            raise FixFromFileProcessingError(f"FIX tag is not numeric: '{tag}'")
        try:
            raw_field.encode("ascii")
        except UnicodeEncodeError as exception:
            raise FixFromFileProcessingError(
                "FIX fields must contain ASCII characters only"
            ) from exception
        fields.append((tag, value))
    return fields


def replace_sequence_number(
    fields: list[tuple[str, str]], sequence_number: int
) -> list[tuple[str, str]]:
    """Require one MsgSeqNum field and replace its value with session state."""
    positions = [i for i, field in enumerate(fields) if field[0] == "34"]
    if len(positions) != 1:
        raise FixFromFileProcessingError(
            "message must contain exactly one MsgSeqNum(34) field"
        )
    result = list(fields)
    result[positions[0]] = ("34", str(sequence_number))
    return result


def frame_message(fields: list[tuple[str, str]]) -> bytes:
    """Frame ordered fields with calculated BodyLength and CheckSum."""
    begin_string = single_value(fields, "8", "BeginString(8)")
    body_fields = [(tag, value) for tag, value in fields if tag != "8"]
    body_bytes = encode_fields(body_fields)
    message_without_checksum = (
        f"8={begin_string}\x019={len(body_bytes):04d}\x01".encode("ascii")
        + body_bytes
    )
    return message_without_checksum + (
        f"10={sum(message_without_checksum) % 256:03d}\x01".encode("ascii")
    )


def single_value(fields: list[tuple[str, str]], tag: str, name: str) -> str:
    """Return exactly one value for a required tag."""
    values = [value for field_tag, value in fields if field_tag == tag]
    if len(values) != 1:
        raise FixFromFileProcessingError(f"message must contain exactly one {name}")
    return values[0]


def optional_single_value(fields: list[tuple[str, str]], tag: str) -> str | None:
    """Return an optional value while rejecting duplicates."""
    values = [value for field_tag, value in fields if field_tag == tag]
    if len(values) > 1:
        raise FixFromFileProcessingError(f"message contains duplicate tag {tag}")
    return values[0] if values else None


def encode_fields(fields: list[tuple[str, str]]) -> bytes:
    """Encode ordered FIX fields with SOH terminators."""
    return "".join(f"{tag}={value}\x01" for tag, value in fields).encode("ascii")


def require_no_argument(function_name: str, argument: str) -> None:
    """Reject arguments for a no-argument function."""
    if argument:
        raise FixFromFileProcessingError(
            f"function '{function_name}' does not accept an argument"
        )


def validate_optional_name(function_name: str, argument: str) -> str | None:
    """Validate an optional symbolic name."""
    return None if not argument else validate_name(function_name, argument)


def validate_required_name(function_name: str, argument: str) -> str:
    """Validate a required symbolic name."""
    if not argument:
        raise FixFromFileProcessingError(f"function '{function_name}' requires a name")
    return validate_name(function_name, argument)


def validate_name(function_name: str, name: str) -> str:
    """Validate a symbolic function argument."""
    if NAME_PATTERN.fullmatch(name) is None:
        raise FixFromFileProcessingError(
            f"function '{function_name}' has an invalid name: '{name}'"
        )
    return name


_formatted_second: list = [None, ""]


def format_current_time() -> str:
    """Return current UTC as a FIX UTC timestamp with nine fractional digits.

    The date and time to the second are formatted once for each second and kept, since a client sending thousands of
    messages a second would otherwise format the same second for every one of them."""
    seconds, fractional_nanoseconds = divmod(time.time_ns(), 1_000_000_000)
    if _formatted_second[0] != seconds:
        _formatted_second[1] = datetime.fromtimestamp(seconds, timezone.utc).strftime("%Y%m%d-%H:%M:%S")
        _formatted_second[0] = seconds
    return f"{_formatted_second[1]}.{fractional_nanoseconds:09d}"


class FixMessageBuffer:
    """Accumulate TCP bytes and extract complete FIX messages."""

    def __init__(self) -> None:
        self._buffer = bytearray()

    def append(self, data: bytes) -> list[bytes]:
        """Append received bytes and return every complete FIX message."""
        self._buffer.extend(data)
        messages: list[bytes] = []
        while (message := self._extract_one()) is not None:
            messages.append(message)
        return messages

    def _align_to_message_prefix(self) -> bool:
        """Align to a complete FIXT header while retaining a possible split prefix."""
        if self._buffer.startswith(FIX_MESSAGE_PREFIX):
            return True
        begin_position = self._buffer.find(FIX_MESSAGE_PREFIX)
        if begin_position >= 0:
            del self._buffer[:begin_position]
            return True
        retained_length = self._partial_prefix_length()
        if len(self._buffer) > retained_length:
            del self._buffer[: len(self._buffer) - retained_length]
        return False

    def _partial_prefix_length(self) -> int:
        """Return the longest buffer suffix matching the start of the FIX prefix."""
        maximum_length = min(len(self._buffer), len(FIX_MESSAGE_PREFIX) - 1)
        for length in range(maximum_length, 0, -1):
            if self._buffer[-length:] == FIX_MESSAGE_PREFIX[:length]:
                return length
        return 0

    def _extract_one(self) -> bytes | None:
        if not self._align_to_message_prefix():
            return None
        length_start = len(FIX_MESSAGE_PREFIX) - 2
        length_end = self._buffer.find(SOH, length_start)
        if length_end < 0:
            return None
        try:
            body_length = int(self._buffer[length_start + 2:length_end])
        except ValueError as exception:
            raise FixProtocolError("inbound BodyLength(9) is not an integer") from exception
        checksum_start = length_end + 1 + body_length
        message_end = checksum_start + len(b"10=000\x01")
        if len(self._buffer) < message_end:
            return None
        if self._buffer[checksum_start:checksum_start + 3] != b"10=":
            raise FixProtocolError("inbound BodyLength(9) does not point to CheckSum(10)")
        message = bytes(self._buffer[:message_end])
        del self._buffer[:message_end]
        validate_wire_message(message)
        return message


def parse_wire_fields(message: bytes) -> list[tuple[str, str]]:
    """Parse ASCII FIX fields while retaining their order."""
    try:
        parts = message.decode("ascii").split("\x01")
    except UnicodeDecodeError as exception:
        raise FixProtocolError("inbound FIX message is not ASCII") from exception
    if parts and not parts[-1]:
        parts.pop()
    fields = []
    for part in parts:
        if "=" not in part:
            raise FixProtocolError(f"inbound FIX field has no '=' separator: '{part}'")
        fields.append(tuple(part.split("=", 1)))
    return fields


def first_field_value(message: bytes, tag: bytes) -> str | None:
    """The value of the first field with tag @p tag in the framed message @p message, or None if it has none.

    Found by searching for SOH, the tag and '=', which marks the start of that field and nothing else, since no value
    may contain SOH; so it gives what fields_to_map(parse_wire_fields(message)) gives for the tag, without splitting the
    whole message into fields. BeginString(8), the one field with no SOH before it, is never asked for."""
    marker = SOH + tag + b"="
    start = message.find(marker)
    if start < 0:
        return None
    start += len(marker)
    return message[start:message.find(SOH, start)].decode("ascii")


def fields_to_map(fields: list[tuple[str, str]]) -> dict[str, str]:
    """Build a first-value lookup map for session fields."""
    result: dict[str, str] = {}
    for tag, value in fields:
        result.setdefault(tag, value)
    return result


def validate_wire_message(message: bytes) -> None:
    """Validate BodyLength and CheckSum for one complete wire message.

    A message whose CheckSum field is the usual three digits and a closing SOH is checked from that field alone, without
    splitting the message into fields: the session splits it once when it handles it, and that refuses text that is not
    ASCII or a field without '='. Any other message is checked in full."""
    checksum_start = message.rfind(b"10=")
    declared = message[checksum_start + 3:-1]
    length_text = message[len(FIX_MESSAGE_PREFIX):message.find(SOH, len(FIX_MESSAGE_PREFIX))]
    if (message.startswith(FIX_MESSAGE_PREFIX) and length_text.isdigit() and len(declared) == 3 and declared.isdigit()
            and message.endswith(SOH)):
        _check_length_and_sum(message, checksum_start, int(length_text), int(declared))
        return
    _validate_wire_message_fully(message)


def _validate_wire_message_fully(message: bytes) -> None:
    """Validate the standard header and trailer, BodyLength and CheckSum of one complete wire message, splitting it into
    fields to do so."""
    fields = parse_wire_fields(message)
    if len(fields) < 3 or fields[0][0] != "8" or fields[1][0] != "9" or fields[-1][0] != "10":
        raise FixProtocolError("inbound FIX message has an invalid standard header or trailer")
    try:
        declared_body_length = int(fields[1][1])
        declared_checksum = int(fields[-1][1])
    except ValueError as exception:
        raise FixProtocolError("inbound BodyLength or CheckSum is not numeric") from exception
    _check_length_and_sum(message, message.rfind(b"10="), declared_body_length, declared_checksum)


def _check_length_and_sum(message: bytes, checksum_start: int, declared_body_length: int, declared_checksum: int) -> None:
    """Check that @p message, whose CheckSum field starts at @p checksum_start, has the body length and checksum it
    declares."""
    second_soh = message.find(SOH, message.find(SOH) + 1)
    actual_body_length = checksum_start - second_soh - 1
    actual_checksum = sum(message[:checksum_start]) % 256
    if actual_body_length != declared_body_length:
        raise FixProtocolError(
            f"inbound BodyLength mismatch: declared {declared_body_length}, calculated {actual_body_length}"
        )
    if actual_checksum != declared_checksum:
        raise FixProtocolError(
            f"inbound CheckSum mismatch: declared {declared_checksum:03d}, calculated {actual_checksum:03d}"
        )


def display_fix(message: bytes) -> str:
    """Render a wire FIX message using visible separators."""
    return message.decode("ascii").replace("\x01", VISIBLE_SEPARATOR)
