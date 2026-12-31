import React from 'react';

/** Drawn twice by diagrams.py: a wide one, and a tall one that can be read on a phone. */
export default function Diagram({name, alt}: {name: string; alt: string}) {
  return (
    <figure className="diagram">
      <picture>
        <source media="(max-width: 640px)" srcSet={`/diagrams/${name}-tall.svg`} />
        <img src={`/diagrams/${name}.svg`} alt={alt} />
      </picture>
    </figure>
  );
}
