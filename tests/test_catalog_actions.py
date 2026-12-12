"""Exercise released CLI entry points on extracted components."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET


def main():
    probe = Path(sys.argv[1]).resolve(strict=True)
    with tempfile.TemporaryDirectory() as temp:
        root = Path(temp) / "Example.SC2Map"
        folder = root / "Base.SC2Data/GameData"
        folder.mkdir(parents=True)
        catalog = folder / "Mixed.xml"
        catalog.write_text('<Catalog><!--keep--><CDataCollectionUnit id="Hero"/>'
                           '<CUnit id="Hero"/><CActorModel id="Shared"/>'
                           '<CEffectDamage id="Orphan"/></Catalog>', encoding="utf-8")
        manifest = folder.parent / "GameData.xml"
        manifest.write_text('<Includes><Catalog path="GameData/Mixed.xml"/></Includes>')
        request = Path(temp) / "request.json"

        def run(action, *, reject=False, **fields):
            request.write_text(json.dumps(dict(action=action, **fields)))
            call = subprocess.run([probe, "--catalog-action", root, request], capture_output=True)
            if reject:
                assert call.returncode != 0, call.stdout
                return
            assert call.returncode == 0, call.stderr.decode()
            return json.loads(call.stdout)

        args = dict(collection="Hero", objects=["Unit,Hero", "Actor,Shared"])
        before = catalog.read_bytes()
        assert len(run("collectionAdd", **args)["added"]) == 2
        run("collectionAdd", reject=True, collection="Hero", objects=["Actor,Absent"], dryRun=False)
        assert catalog.read_bytes() == before
        run("collectionAdd", **args, dryRun=False)
        assert run("collectionAdd", **args, dryRun=False)["changed"] == []
        assert [x.get("Entry") for x in ET.parse(catalog).findall(".//DataRecord")] == args["objects"]
        assert b"<!--keep-->" in catalog.read_bytes()
        preview = run("unused")
        assert "Effect,Orphan" in preview["candidates"], preview
        run("unused", reject=True, objects=["Actor,Shared"], dryRun=False)
        assert run("unused", objects=["Effect,Orphan"], dryRun=False)["removed"] == 1
        assert ET.parse(catalog).find("CEffectDamage") is None
        assert ET.parse(catalog).find("CActorModel") is not None


if __name__ == "__main__":
    main()
