// a packed run unpacked as it comes (unpack.h). LZ4's block format: sequences of a token (literals' count in its high 4 bits, the match's
// length - 4 in its low 4; 15 in either: more of it in the bytes after, until one under 255), the literals, then the match: a 16-bit offset
// back into what was written, and its length. The last sequence has literals and no match: the run ends when its size is written
#include <lucid/unpack.h>

enum { IDLE, TOKEN, LITERAL_COUNT, LITERALS, OFFSET_LOW, OFFSET_HIGH, MATCH_LENGTH, COPY, DONE };

void lucid_unpack_begin( lucid_unpack* u, uint8_t method, uint8_t* out, uint32_t size ) {
	u->out = out;
	u->size = size;
	u->at = u->literals = u->match = u->offset = 0;
	u->method = method;
	u->token = 0;
	u->bad = method != LUCID_PACK_LZ4;
	u->state = TOKEN;
}

int lucid_unpack_owed( const lucid_unpack* u ) { return !u->bad && u->state == COPY; }

int lucid_unpack_done( const lucid_unpack* u ) { return !u->bad && u->state == DONE; }

// the literals written: the end of the run, or a match next
static void afterLiterals( lucid_unpack* u ) { u->state = u->at == u->size ? DONE : OFFSET_LOW; }

size_t lucid_unpack_input( lucid_unpack* u, const uint8_t* in, size_t size, uint32_t budget ) {
	size_t i = 0;
	uint32_t written = 0;
	while ( !u->bad && written < budget ) {
		if ( u->state == COPY ) {
			// (byte by byte: a match may overlap what it writes)
			uint32_t n = u->match < budget - written ? u->match : budget - written;
			const uint8_t* from = u->out + u->at - u->offset;
			uint8_t* to = u->out + u->at;
			u->at += n;
			u->match -= n;
			written += n;
			while ( n-- ) *to++ = *from++;
			if ( !u->match ) u->state = TOKEN;
			continue;
		}
		if ( u->state == LITERALS ) {
			uint32_t n = u->literals < budget - written ? u->literals : budget - written;
			if ( n > size - i ) n = (uint32_t) ( size - i );
			if ( !n ) break;
			uint8_t* to = u->out + u->at;
			u->at += n;
			u->literals -= n;
			written += n;
			while ( n-- ) *to++ = in[i++];
			if ( !u->literals ) afterLiterals( u );
			continue;
		}
		if ( i == size ) break;
		const uint8_t b = in[i++];
		switch ( u->state ) {
			case TOKEN:
				u->token = b;
				u->literals = b >> 4;
				if ( u->literals == 15 ) u->state = LITERAL_COUNT;
				else if ( u->literals ) u->state = LITERALS;
				else afterLiterals( u );
				break;
			case LITERAL_COUNT:
				u->literals += b;
				if ( u->literals > u->size ) u->bad = 1; // (before it could wrap)
				if ( b != 255 ) u->state = LITERALS;
				break;
			case OFFSET_LOW: u->offset = b; u->state = OFFSET_HIGH; break;
			case OFFSET_HIGH:
				u->offset |= (uint32_t) b << 8;
				u->match = u->token & 15;
				u->state = u->match == 15 ? MATCH_LENGTH : COPY;
				break;
			case MATCH_LENGTH:
				u->match += b;
				if ( u->match > u->size ) u->bad = 1;
				if ( b != 255 ) u->state = COPY;
				break;
			default: u->bad = 1; break; // (IDLE, or after the end)
		}
		if ( u->state == LITERALS && u->literals > u->size - u->at ) u->bad = 1;
		if ( u->state == COPY ) {
			u->match += 4;
			if ( u->offset == 0 || u->offset > u->at || u->match > u->size - u->at ) u->bad = 1;
		}
	}
	return i;
}
