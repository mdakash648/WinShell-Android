import path from 'node:path';

// The documents link to files of the repository, which are not pages here: those links go to GitHub.
type Node = {type: string; url?: string; children?: Node[]};
const docs = path.resolve(__dirname, '../../docs');

export default function repoLinks() {
  return (tree: Node, file: {path: string}) => {
    const visit = (node: Node) => {
      if (node.type === 'link' && node.url && !/^([a-z]+:|#|\/)/i.test(node.url)) {
        const [target, anchor] = node.url.split('#');
        const full = path.resolve(path.dirname(file.path), target);
        if (!full.startsWith(docs + path.sep)) {
          const inRepo = path.relative(path.dirname(docs), full).split(path.sep).join('/');
          node.url = `https://github.com/everettjf/PocketNT/blob/main/${inRepo}${anchor ? `#${anchor}` : ''}`;
        }
      }
      node.children?.forEach(visit);
    };
    visit(tree);
  };
}
