"""Every game address in the source needs a rule in src/version/rules.txt, else it is 0 on other game versions. Needs no game."""
import re
import unittest
from pathlib import Path

SRC = Path(__file__).resolve().parents[1] / 'src'


class Rules(unittest.TestCase):
    def test_every_address_has_a_rule(self):
        rules = {int(line.split('\t')[1], 16) for line in (SRC / 'version/rules.txt').read_text().splitlines() if line.startswith('A\t')}
        used = {}
        for f in [*SRC.glob('**/*.cpp'), *SRC.glob('**/*.h')]:
            text = f.read_text(errors='replace')
            for call in re.findall(r'\b(?:BuildRva|GameAddress|Rva)\(([^()]*)', text) + re.findall(r'kHooked\[\] = \{(.*?)\};', text, re.S):
                for x in re.findall(r'\b0x[0-9A-Fa-f]{5,8}\b', call):
                    used[int(x, 16)] = f.name
        self.assertGreater(len(used), 100)
        self.assertEqual({hex(a): f for a, f in used.items() if a not in rules}, {})


if __name__ == '__main__':
    unittest.main()
