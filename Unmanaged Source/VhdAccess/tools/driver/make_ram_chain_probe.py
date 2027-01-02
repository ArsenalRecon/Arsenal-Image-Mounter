"""Extract the production kernel chain and path walk for controlled OS calls."""
import argparse
from pathlib import Path


def region(s, a, b):
    if s.count(a) != 1 or s.count(b) != 1:
        raise ValueError('RAM chain source boundaries changed')
    return s[s.index(a):s.index(b)]


if __name__ == '__main__':
    p = argparse.ArgumentParser()
    p.add_argument('--source', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()
    s = a.source.read_text()
    a.output.write_text('#ifdef RAM_CHAIN_TYPES\n'+
        region(s, '#define MAX_PATH_COMPONENTS ', 'static int lookup_missing(')+
        '#endif\n#ifdef RAM_CHAIN_FUNCTIONS\n'+
        s[s.index('static int lookup_missing('):]+'#endif\n')
