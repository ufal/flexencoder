"""Test that xidx multipart regions contain exactly one written token."""
import struct
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path

with tempfile.TemporaryDirectory() as temporary:
    project = Path(temporary)
    directory = project / "xmlfiles"
    directory.mkdir()
    settings = project / "settings.xml"
    settings.write_text('''<ttsettings><cqp toktype="d"><pattributes><item key="form"/>
</pattributes><sattributes><item key="contr" level="tok[dtok]"/>
<item key="s" level="s"/></sattributes></cqp></ttsettings>''')
    parts = '<dtok id="d-{0}-1" form="é"/><dtok id="d-{0}-2" form="č"/>'
    def token(number):
        return f'<tok id="w-{number}">éč{parts.format(number)}</tok>'
    for document in ('one', 'two'):
        contents = (f'<s id="s1">{token(1)}<tok id="w-2">ů</tok>{token(3)}</s>'
                    f'<s id="s2">{token(4)}{token(5)}<tok id="w-6">ř</tok>{token(7)}</s>')
        (directory / (document + ".xml")).write_text(f"<TEI><text>{contents}</text></TEI>", encoding="utf-8")
    index = project / "xidx"
    subprocess.run([sys.argv[1], "--project-root", str(project), "--settings", str(settings),
                    "--output-xidx", str(index)], check=True, capture_output=True)
    def table(name):
        return (index / name).read_text().splitlines()
    documents = [(project / file).read_bytes() for file in table("docs.tbl")]
    types = table("region_types.tbl")
    ids = table("region_ids.tbl")
    token_ids = table("tok_ids.tbl")
    tokens = list(struct.iter_unpack("<QI4xQQI4x", (index / "tokens.bin").read_bytes()))
    assert len(tokens) == 24
    for _, doc, start, end, key in tokens:
        element = ET.fromstring(documents[doc][start:end])
        assert element.get("id") == token_ids[key]
        assert element.tag in {"tok", "dtok"}
    regions = [r for r in struct.iter_unpack("<IIQQQQQII", (index / "regions.bin").read_bytes())
               if types[r[0]] == "contr"]
    assert len(regions) == 10
    for _, doc, _, lo, hi, start, end, key, _ in regions:
        token = ET.fromstring(documents[doc][start:end])
        assert token.tag == "tok" and token.get("id") == ids[key]
        assert hi == lo + 1
        assert [n.get("id") for n in token] == [token_ids[tokens[i][4]] for i in (lo, hi)]
