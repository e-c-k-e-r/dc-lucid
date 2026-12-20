// a packed run unpacked as it comes (unpack.h)
#include <lucid/unpack.h>

enum { IDLE, TOKEN, LITERAL_COUNT, LITERALS, OFFSET_LOW, OFFSET_HIGH, MATCH_LENGTH, COPY, HEADER, START, SYMBOL, DONE };

void lucid_unpack_begin( lucid_unpack* u, uint8_t method, uint8_t* out, uint32_t size, uint32_t packed ) {
	u->out = out;
	u->size = size;
	u->at = 0;
	u->packed = packed;
	u->taken = 0;
	u->method = method;
	u->bad = 0;
	if ( method == LUCID_PACK_LZ4 ) {
		u->m.lz4.literals = u->m.lz4.match = u->m.lz4.offset = 0;
		u->state = TOKEN;
	} else if ( method == LUCID_PACK_LZMA ) {
		u->m.lzma.have = u->m.lzma.pos = 0;
		u->m.lzma.match = 0;
		u->state = HEADER;
	} else u->bad = 1;
}

int lucid_unpack_done( const lucid_unpack* u ) { return !u->bad && u->state == DONE; }

// LZ4's block format: sequences of a token (literals' count in its high 4 bits, the match's length - 4 in its low 4; 15 in either: more of
// it in the bytes after, until one under 255), the literals, then the match: a 16-bit offset back into what was written, and its length.
// The last sequence has literals and no match: the run ends when its size is written

// (the literals written: the end of the run, or a match next)
static void afterLiterals( lucid_unpack* u ) { u->state = u->at == u->size ? DONE : OFFSET_LOW; }

static size_t inputLz4( lucid_unpack* u, const uint8_t* in, size_t size, uint32_t budget ) {
	size_t i = 0;
	uint32_t written = 0;
	while ( !u->bad && written < budget ) {
		if ( u->state == COPY ) {
			// (byte by byte: a match may overlap what it writes)
			uint32_t n = u->m.lz4.match < budget - written ? u->m.lz4.match : budget - written;
			const uint8_t* from = u->out + u->at - u->m.lz4.offset;
			uint8_t* to = u->out + u->at;
			u->at += n;
			u->m.lz4.match -= n;
			written += n;
			while ( n-- ) *to++ = *from++;
			if ( !u->m.lz4.match ) u->state = TOKEN;
			continue;
		}
		if ( u->state == LITERALS ) {
			uint32_t n = u->m.lz4.literals < budget - written ? u->m.lz4.literals : budget - written;
			if ( n > size - i ) n = (uint32_t) ( size - i );
			if ( !n ) break;
			uint8_t* to = u->out + u->at;
			u->at += n;
			u->m.lz4.literals -= n;
			written += n;
			while ( n-- ) *to++ = in[i++];
			if ( !u->m.lz4.literals ) afterLiterals( u );
			continue;
		}
		if ( i == size ) break;
		const uint8_t b = in[i++];
		switch ( u->state ) {
			case TOKEN:
				u->m.lz4.token = b;
				u->m.lz4.literals = b >> 4;
				if ( u->m.lz4.literals == 15 ) u->state = LITERAL_COUNT;
				else if ( u->m.lz4.literals ) u->state = LITERALS;
				else afterLiterals( u );
				break;
			case LITERAL_COUNT:
				u->m.lz4.literals += b;
				if ( u->m.lz4.literals > u->size ) u->bad = 1; // (before it could wrap)
				if ( b != 255 ) u->state = LITERALS;
				break;
			case OFFSET_LOW: u->m.lz4.offset = b; u->state = OFFSET_HIGH; break;
			case OFFSET_HIGH:
				u->m.lz4.offset |= (uint32_t) b << 8;
				u->m.lz4.match = u->m.lz4.token & 15;
				u->state = u->m.lz4.match == 15 ? MATCH_LENGTH : COPY;
				break;
			case MATCH_LENGTH:
				u->m.lz4.match += b;
				if ( u->m.lz4.match > u->size ) u->bad = 1;
				if ( b != 255 ) u->state = COPY;
				break;
			default: u->bad = 1; break; // (after the end)
		}
		if ( u->state == LITERALS && u->m.lz4.literals > u->size - u->at ) u->bad = 1;
		if ( u->state == COPY ) {
			u->m.lz4.match += 4;
			if ( u->m.lz4.offset == 0 || u->m.lz4.offset > u->at || u->m.lz4.match > u->size - u->at ) u->bad = 1;
		}
	}
	u->taken += (uint32_t) i;
	if ( u->taken > u->packed ) u->bad = 1;
	return i;
}

// LZMA1 (as its specification has it): a range coder's bits, each with a probability that learns, for literals (from the byte before and
// the position; after a match, the byte the match would have given too) and matches (a length; a distance, or one of the last four again).
// A symbol is decoded only with enough of its bytes come (26 at most), or all of them

enum {
	IS_MATCH = 0,
	IS_REP = IS_MATCH + 12 * 16,
	IS_REP_G0 = IS_REP + 12,
	IS_REP_G1 = IS_REP_G0 + 12,
	IS_REP_G2 = IS_REP_G1 + 12,
	IS_REP0_LONG = IS_REP_G2 + 12,
	POS_SLOT = IS_REP0_LONG + 12 * 16,
	SPEC_POS = POS_SLOT + 4 * 64,
	ALIGN = SPEC_POS + 114,
	LENGTHS = ALIGN + 16,
	REP_LENGTHS = LENGTHS + 514,
	LITERAL = REP_LENGTHS + 514, // (1846)
};
// (a length coder's: two choices, 3 bits for each position state's lengths 0..7 and 8..15, 8 bits for 16..271)
enum { CHOICE = 0, CHOICE2 = 1, LOW = 2, MID = LOW + 16 * 8, HIGH = MID + 16 * 8 };
#define MARGIN 26

typedef struct lucid_unpack_lzma lzma_t;

static uint32_t next( lzma_t* z ) {
	if ( z->pos < z->have ) return z->in[z->pos++];
	z->under = 1;
	return 0;
}

static void normalize( lzma_t* z ) {
	if ( z->range < ( 1u << 24 ) ) {
		z->range <<= 8;
		z->code = ( z->code << 8 ) | next( z );
	}
}

static uint32_t bit( lzma_t* z, uint16_t* p ) {
	const uint32_t bound = ( z->range >> 11 ) * *p;
	uint32_t b;
	if ( z->code < bound ) {
		z->range = bound;
		*p = (uint16_t) ( *p + ( ( 2048 - *p ) >> 5 ) );
		b = 0;
	} else {
		z->range -= bound;
		z->code -= bound;
		*p = (uint16_t) ( *p - ( *p >> 5 ) );
		b = 1;
	}
	normalize( z );
	return b;
}

static uint32_t tree( lzma_t* z, uint16_t* p, int bits ) {
	uint32_t m = 1;
	for ( int i = 0; i < bits; ++i ) m = ( m << 1 ) | bit( z, &p[m] );
	return m - ( 1u << bits );
}

static uint32_t reverse( lzma_t* z, uint16_t* p, int bits ) {
	uint32_t m = 1, symbol = 0;
	for ( int i = 0; i < bits; ++i ) {
		const uint32_t b = bit( z, &p[m] );
		m = ( m << 1 ) | b;
		symbol |= b << i;
	}
	return symbol;
}

static uint32_t direct( lzma_t* z, int bits ) {
	uint32_t r = 0;
	while ( bits-- ) {
		z->range >>= 1;
		const uint32_t b = z->code >= z->range;
		if ( b ) z->code -= z->range;
		r = ( r << 1 ) | b;
		normalize( z );
	}
	return r;
}

static uint32_t length( lzma_t* z, uint16_t* p, uint32_t posState ) {
	if ( !bit( z, &p[CHOICE] ) ) return tree( z, p + LOW + ( posState << 3 ), 3 );
	if ( !bit( z, &p[CHOICE2] ) ) return 8 + tree( z, p + MID + ( posState << 3 ), 3 );
	return 16 + tree( z, p + HIGH, 8 );
}

static uint32_t distance( lzma_t* z, uint32_t length ) {
	const uint32_t slot = tree( z, z->probs + POS_SLOT + ( ( length < 3 ? length : 3 ) << 6 ), 6 );
	if ( slot < 4 ) return slot;
	const int bits = (int) ( slot >> 1 ) - 1;
	const uint32_t base = ( 2 | ( slot & 1 ) ) << bits;
	if ( slot < 14 ) return base + reverse( z, z->probs + SPEC_POS - 1 + base - slot, bits );
	return base + ( direct( z, bits - 4 ) << 4 ) + reverse( z, z->probs + ALIGN, 4 );
}

// one symbol: a literal written, or a match begun (its bytes are written after, as the budget allows)
static void symbol( lucid_unpack* u, lzma_t* z ) {
	const uint32_t posState = u->at & ( ( 1u << z->pb ) - 1 );
	if ( !bit( z, &z->probs[IS_MATCH + ( z->state << 4 ) + posState] ) ) {
		const uint32_t before = u->at && z->lc ? u->out[u->at - 1] : 0;
		uint16_t* p = z->probs + LITERAL + 0x300 * ( ( ( u->at & ( ( 1u << z->lp ) - 1 ) ) << z->lc ) + ( before >> ( 8 - z->lc ) ) );
		uint32_t s = 1;
		if ( z->state >= 7 ) {
			uint32_t matched = u->out[u->at - z->rep[0] - 1];
			do {
				const uint32_t m = ( matched >> 7 ) & 1;
				matched <<= 1;
				const uint32_t b = bit( z, &p[( ( 1 + m ) << 8 ) + s] );
				s = ( s << 1 ) | b;
				if ( m != b ) break;
			} while ( s < 0x100 );
		}
		while ( s < 0x100 ) s = ( s << 1 ) | bit( z, &p[s] );
		u->out[u->at++] = (uint8_t) s;
		z->state = z->state < 4 ? 0 : z->state < 10 ? z->state - 3 : z->state - 6;
		return;
	}
	uint32_t n;
	if ( !bit( z, &z->probs[IS_REP + z->state] ) ) {
		z->rep[3] = z->rep[2];
		z->rep[2] = z->rep[1];
		z->rep[1] = z->rep[0];
		n = length( z, z->probs + LENGTHS, posState );
		z->state = z->state < 7 ? 7 : 10;
		z->rep[0] = distance( z, n );
		// (an end marker: allowed where the run ends)
		if ( z->rep[0] == 0xFFFFFFFFu ) { u->state = DONE; u->bad = u->at != u->size; return; }
	} else {
		if ( !bit( z, &z->probs[IS_REP_G0 + z->state] ) ) {
			if ( !bit( z, &z->probs[IS_REP0_LONG + ( z->state << 4 ) + posState] ) ) {
				// (one byte, from the last distance)
				if ( z->rep[0] >= u->at ) { u->bad = 1; return; }
				z->state = z->state < 7 ? 9 : 11;
				u->out[u->at] = u->out[u->at - z->rep[0] - 1];
				++u->at;
				return;
			}
		} else {
			uint32_t d;
			if ( !bit( z, &z->probs[IS_REP_G1 + z->state] ) ) d = z->rep[1];
			else {
				if ( !bit( z, &z->probs[IS_REP_G2 + z->state] ) ) d = z->rep[2];
				else {
					d = z->rep[3];
					z->rep[3] = z->rep[2];
				}
				z->rep[2] = z->rep[1];
			}
			z->rep[1] = z->rep[0];
			z->rep[0] = d;
		}
		n = length( z, z->probs + REP_LENGTHS, posState );
		z->state = z->state < 7 ? 8 : 11;
	}
	z->match = n + 2;
	if ( z->rep[0] >= u->at || z->match > u->size - u->at ) u->bad = 1;
}

static size_t inputLzma( lucid_unpack* u, const uint8_t* in, size_t size, uint32_t budget ) {
	lzma_t* z = &u->m.lzma;
	size_t i = 0;
	uint32_t written = 0;
	while ( !u->bad && written < budget ) {
		if ( z->match ) {
			// (byte by byte: a match may overlap what it writes)
			uint32_t n = z->match < budget - written ? z->match : budget - written;
			const uint8_t* from = u->out + u->at - z->rep[0] - 1;
			uint8_t* to = u->out + u->at;
			u->at += n;
			z->match -= n;
			written += n;
			while ( n-- ) *to++ = *from++;
			if ( !z->match && u->at == u->size ) u->state = DONE;
			continue;
		}
		// (what has come, kept: the decoded part let go once it is half the room)
		if ( z->pos >= sizeof( z->in ) / 2 ) {
			for ( uint32_t k = z->pos; k < z->have; ++k ) z->in[k - z->pos] = z->in[k];
			z->have = (uint8_t) ( z->have - z->pos );
			z->pos = 0;
		}
		while ( z->have < sizeof( z->in ) && i < size ) {
			z->in[z->have++] = in[i++];
			if ( ++u->taken > u->packed ) { u->bad = 1; break; }
		}
		const uint32_t left = (uint32_t) ( z->have - z->pos );
		const int all = u->taken == u->packed;
		// (after the end: the range coder's last bytes, unread)
		if ( u->state == DONE ) {
			z->pos = z->have;
			if ( i == size || u->bad ) break;
			continue;
		}
		if ( u->state == HEADER ) {
			if ( left < 5 ) { u->bad = all; break; }
			uint32_t d = next( z );
			for ( int k = 0; k < 4; ++k ) next( z ); // (the dictionary's size: all of what is written is)
			if ( d >= 9 * 5 * 5 ) { u->bad = 1; break; }
			z->lc = (uint8_t) ( d % 9 );
			d /= 9;
			z->lp = (uint8_t) ( d % 5 );
			z->pb = (uint8_t) ( d / 5 );
			if ( z->lc + z->lp > LUCID_UNPACK_LZMA_LCLP ) { u->bad = 1; break; }
			for ( uint32_t k = 0; k < 1846u + ( 0x300u << ( z->lc + z->lp ) ); ++k ) z->probs[k] = 1024;
			z->rep[0] = z->rep[1] = z->rep[2] = z->rep[3] = 0;
			z->state = 0;
			u->state = START;
			continue;
		}
		if ( u->state == START ) {
			if ( left < 5 ) { u->bad = all; break; }
			if ( next( z ) != 0 ) { u->bad = 1; break; }
			z->code = next( z ) << 24;
			z->code |= next( z ) << 16;
			z->code |= next( z ) << 8;
			z->code |= next( z );
			z->range = 0xFFFFFFFFu;
			z->under = 0;
			u->state = u->at == u->size ? DONE : SYMBOL;
			continue;
		}
		if ( left < MARGIN && !all ) break;
		symbol( u, z );
		written += 8; // (a symbol's bits cost about what 8 bytes copied do)
		if ( z->under ) u->bad = 1;
		if ( u->state == SYMBOL && !z->match && u->at == u->size ) u->state = DONE;
	}
	return i;
}

size_t lucid_unpack_input( lucid_unpack* u, const uint8_t* in, size_t size, uint32_t budget ) {
	if ( u->bad ) return 0;
	if ( u->method == LUCID_PACK_LZ4 && u->state != IDLE ) return inputLz4( u, in, size, budget );
	if ( u->method == LUCID_PACK_LZMA && u->state != IDLE ) return inputLzma( u, in, size, budget );
	u->bad = 1; // (never begun)
	return size ? 1 : 0;
}

int lucid_unpack_owed( const lucid_unpack* u ) {
	if ( u->bad ) return 0;
	if ( u->method == LUCID_PACK_LZ4 ) return u->state == COPY;
	if ( u->method == LUCID_PACK_LZMA ) {
		const lzma_t* z = &u->m.lzma;
		return z->match || ( u->state != DONE && ( z->have - z->pos >= MARGIN || u->taken == u->packed ) );
	}
	return 0;
}
