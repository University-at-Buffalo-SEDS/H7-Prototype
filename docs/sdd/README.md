# H7 Prototype firmware design

This Software Design Document describes the firmware at `794a3958f7a5`. Timing values come from the source and build defaults. They have not been measured on hardware.

[Read the PDF](../H7-Prototype-SDD.pdf) · [Download the Overleaf project](../H7-Prototype-SDD-Overleaf.zip)

Edit `sections/` for the write-up and `figures/` for TikZ diagrams. Update the firmware revision in `sections/guide.tex` and this file when refreshing the design. To use Overleaf, upload the ZIP as a new project and select XeLaTeX and `main.tex`.

## Rebuild both deliverables

From this directory with TeX Live and zip installed, run

```sh
latexmk -xelatex -interaction=nonstopmode -halt-on-error -outdir=build main.tex
cp build/main.pdf ../H7-Prototype-SDD.pdf
zip -FS ../H7-Prototype-SDD-Overleaf.zip main.tex metadata.tex layout.tex ubseds-brand.sty README.md assets/README.md assets/ubseds-logo.png sections/*.tex figures/*.tex
```

## Host checks

From the firmware repository root, run

```sh
python3 -B -m unittest discover -s tests -p 'test_app_*.py'
python3 -B -m unittest discover -s tests -p test_board_layout.py
python3 -B -m unittest discover -s tests -p test_boot_confirm.py
```

32 selected host checks passed. Recheck the configuration and timing on the target before treating these values as measured performance.
