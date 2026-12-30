// #embed: the file's bytes as a list of integers, with its parameters
const unsigned char all[] = {
#embed "embed.dat"
};
const unsigned char two[] = {
#embed "embed.dat" limit(2)
};
#define LIMIT 1
const unsigned char one[] = {
#embed "embed.dat" limit(LIMIT) prefix(0x10, ) suffix(, 0x20)
};
const unsigned char none[] = {
#embed "empty.dat" if_empty(-1) prefix(nope) suffix(nope)
};
#if __has_embed("embed.dat") == 1 && __has_embed("empty.dat") == 2 && !__has_embed("missing.dat")
has_embed
#endif
int after;
